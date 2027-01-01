/*
*  Copyright 2026 Ivan Ryabov
*
*  Licensed under the Apache License, Version 2.0 (the "License");
*  you may not use this file except in compliance with the License.
*  You may obtain a copy of the License at
*
*      http://www.apache.org/licenses/LICENSE-2.0
*
*  Unless required by applicable law or agreed to in writing, software
*  distributed under the License is distributed on an "AS IS" BASIS,
*  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
*  See the License for the specific language governing permissions and
*  limitations under the License.
*/
/*******************************************************************************
 * libtribe Example: Asio UDP Partial-View SWIM Peer Node
 *	@file		examples/tribe_peer.cpp
 *	@brief		Driver combining TribeEngine, standalone Asio, libclime, libkvic and HMAC-SHA256
 ******************************************************************************/
#include "datagramSocket.hpp"
#include "peerTelemetry.hpp"

#include "tribe/ostream.hpp"
#include "tribe/protocol/seal.hpp"
#include "tribe/tribe.hpp"

#include <clime/parser.hpp>
#include <kvic/kvic.hpp>
#include <logq/log.hpp>
#include <metriq/collector.hpp>
#include <solace/inplaceVector.hpp>
#include <solace/output_utils.hpp>
#include <solace/version.hpp>
#include <spdlog/fmt/ostr.h>  // fmt::streamed

#include <asio/io_context.hpp>
#include <asio/ip/host_name.hpp>
#include <asio/signal_set.hpp>
#include <asio/steady_timer.hpp>

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <random>
#include <string>
#include <string_view>


using namespace Solace;
using namespace tribe;
using namespace tribe::example;


namespace /* anonymous */ {

Version const         AppVersion{0, 1, 0};
constexpr std::size_t MaxCliSeeds       = 16;

/// Batches to receive before timers and signals get their turn.
constexpr std::size_t MaxBatchesInARow  = 4;

/// Driver-owned configuration loaded from optional libkvic .cfg file and overridden by libclime CLI flags.
struct PeerConfig {
	StringView                          configFile{};
	uint32                              clusterId{1};
	NodeID                              nodeId{};  ///< 0 => a random one.
	uint64                              generation{0};  ///< 0 => the time of day in milliseconds.
	StringView                          bindText{"127.0.0.1:0"};
	StringView                          clusterSecret{};
	uint8                               secretNumber{1};    ///< The same on all nodes, and another one for each secret.
	StringView                          acceptedSecret{};   ///< A second one, while the secret is changed.
	uint8                               acceptedNumber{0};
	uint32                              maxPeers{8};
	uint32                              targetPeers{6};
	uint32                              maxSeeds{16};
	uint32                              probeIntervalMs{500};
	uint32                              ackTimeoutMs{200};
	uint32                              suspicionMult{2};
	uint32                              suspicionMaxMult{3};
	uint32                              indirectProbes{2};
	uint32                              samplingRate{3};
	uint32                              seedRetryMs{500};
	uint32                              maxBootstrapBackoffMs{10000};
	uint32                              durationMs{0};
	uint32                              statsIntervalMs{10000};  ///< Between two reports. 0 => only at the end.
	StringView                          telemetry{};             ///< Where metrics are sent. Empty => nowhere.
	uint32                              telemetryInterval{0};    ///< Seconds. 0 => that of metriq::Collector.
	SocketSettings                      socket{};
	bool                                allowRedirect{true};
	bool                                promiscuous{true};
	bool                                allowJoin{true};
	bool                                noLeave{false};
	InplaceVector<Address, MaxCliSeeds> seeds{};
};


/// Load base defaults from a libkvic config file; backing storage is returned in @p storage so views stay alive.
bool
loadConfigFile(StringView path, std::string& storage, PeerConfig& config) {
	std::string const pathStr{path.data(), path.size()};
	std::ifstream     file{pathStr, std::ios::binary};
	if (!file) {
		std::cerr << "Failed to open config file: " << pathStr << '\n';

		return false;
	}

	storage.assign(std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{});
	auto const maybeParsed = kvic::parseConfig(StringView{storage.data(), storage.size()});
	if (!maybeParsed) {
		std::cerr << "Failed to parse config file '" << pathStr << "': " << maybeParsed.getError() << '\n';

		return false;
	}

	auto const& cfg = *maybeParsed;
	if (auto v = cfg.getAs<uint32>("cluster-id"); v)       { config.clusterId = *v; }
	if (auto v = cfg.get("node-id"); v) {
		auto const maybeId = tryParseNodeID(*v);
		if (!maybeId) {
			std::cerr << "Invalid node-id in config file: '" << *v << "'. It has 1 to 32 hexadecimal digits\n";

			return false;
		}
		config.nodeId = *maybeId;
	}
	if (auto v = cfg.get("bind"); v)                       { config.bindText = *v; }
	if (auto v = cfg.get("cluster-secret"); v)             { config.clusterSecret = *v; }
	if (auto v = cfg.getAs<uint8>("cluster-secret-number"); v) { config.secretNumber = *v; }
	if (auto v = cfg.get("accepted-secret"); v)            { config.acceptedSecret = *v; }
	if (auto v = cfg.getAs<uint8>("accepted-secret-number"); v) { config.acceptedNumber = *v; }
	if (auto v = cfg.getAs<uint32>("max-peers"); v)        { config.maxPeers = *v; }
	if (auto v = cfg.getAs<uint32>("target-peers"); v)     { config.targetPeers = *v; }
	if (auto v = cfg.getAs<uint32>("max-seeds"); v)        { config.maxSeeds = *v; }
	if (auto v = cfg.getAs<uint32>("probe-interval-ms"); v) { config.probeIntervalMs = *v; }
	if (auto v = cfg.getAs<uint32>("ack-timeout-ms"); v)   { config.ackTimeoutMs = *v; }
	if (auto v = cfg.getAs<uint32>("suspicion-mult"); v)   { config.suspicionMult = *v; }
	if (auto v = cfg.getAs<uint32>("suspicion-max-mult"); v) { config.suspicionMaxMult = *v; }
	if (auto v = cfg.getAs<uint32>("indirect-probes"); v)  { config.indirectProbes = *v; }
	if (auto v = cfg.getAs<uint32>("sample"); v)           { config.samplingRate = *v; }
	if (auto v = cfg.getAs<uint32>("seed-retry-ms"); v)    { config.seedRetryMs = *v; }
	if (auto v = cfg.getAs<uint32>("duration-ms"); v)      { config.durationMs = *v; }
	if (auto v = cfg.getAs<uint32>("stats-interval-ms"); v) { config.statsIntervalMs = *v; }
	if (auto v = cfg.get("telemetry"); v)                  { config.telemetry = *v; }
	if (auto v = cfg.getAs<uint32>("telemetry-interval"); v) { config.telemetryInterval = *v; }
	if (auto v = cfg.getAs<uint32>("receive-buffer"); v)   { config.socket.receiveBufferBytes = *v; }
	if (auto v = cfg.getAs<uint32>("send-buffer"); v)      { config.socket.sendBufferBytes = *v; }
	if (auto v = cfg.getAs<bool>("batch-calls"); v)        { config.socket.useBatchCalls = *v; }
	if (auto v = cfg.getAs<bool>("allow-redirect"); v)     { config.allowRedirect = *v; }
	if (auto v = cfg.getAs<bool>("promiscuous"); v)        { config.promiscuous = *v; }
	if (auto v = cfg.getAs<bool>("allow-join"); v)         { config.allowJoin = *v; }
	if (auto v = cfg.getAs<bool>("no-leave"); v)           { config.noLeave = *v; }

	for (auto const& entry : cfg) {
		if (entry.key == StringView{"seed"}) {
			auto const maybeSeed = tryParseAddress(entry.value);
			if (!maybeSeed) {
				std::cerr << "Invalid seed in config file: '" << entry.value << "'\n";

				return false;
			}
			static_cast<void>(config.seeds.push_back(*maybeSeed));
		}
	}

	return true;
}


/// A random id that no other node has.
NodeID
makeRandomId() {
	std::random_device entropy{};
	auto const         next = [&entropy] { return (static_cast<uint64>(entropy()) << 32U) | entropy(); };
	NodeID             id{.low = next(), .high = next()};
	while (id == NodeID{}) {
		id.low = next();
	}

	return id;
}


/// The secrets of a cluster, as they are in the settings.
struct Secrets {
	struct Secret {
		uint8       number{0};
		std::string text{};

		Seal::Secret forSeal() const noexcept { return {.number = number, .bytes = wrapMemory(text.data(), text.size())}; }
	};

	Secret signing{};
	Secret accepted{};

	explicit Secrets(PeerConfig const& config)
		: signing{config.secretNumber, {config.clusterSecret.data(), config.clusterSecret.size()}}
		, accepted{config.acceptedNumber, {config.acceptedSecret.data(), config.acceptedSecret.size()}}
	{}

	/// @return What is wrong with these secrets, or nothing.
	std::string_view findProblem() const noexcept {
		if (signing.text.empty() && !accepted.text.empty()) {
			return "accepted-secret has no effect without cluster-secret";
		}
		if (signing.number == 0 || (!accepted.text.empty() && accepted.number == 0)) {
			return "each needs a number from 1 to 255: cluster-secret-number, accepted-secret-number";
		}
		if (!accepted.text.empty() && accepted.number == signing.number) {
			return "the two need different numbers";
		}

		return {};
	}

	/// @return Why a node can not change to these secrets while it runs with those of @p old, or nothing.
	std::string_view findProblemAfter(Secrets const& old) const noexcept {
		if (signing.text.empty() != old.signing.text.empty()) {
			return "a cluster can not get its first secret, or lose its last one, while it runs";
		}
		for (auto const* now : {&signing, &accepted}) {
			for (auto const* before : {&old.signing, &old.accepted}) {
				if (!now->text.empty() && !before->text.empty() && now->number == before->number
					&& now->text != before->text) {
					return "a new secret needs a new number, or other nodes take it for the old one";
				}
			}
		}

		return findProblem();
	}

	/// @pre findProblem() has found nothing.
	void applyTo(Seal& seal) const {
		if (signing.text.empty()) {
			return;
		}
		auto const second = accepted.text.empty() ? Optional<Seal::Secret>{none} : Optional<Seal::Secret>{accepted.forSeal()};
		if (!seal.setKeys(signing.forSeal(), second)) {
			throw std::runtime_error{"The secrets of the cluster can not be used"};
		}
	}
};


class AsioTribeNode {
public:
	AsioTribeNode(asio::io_context& io,
				  logq::Log& log,
				  Address const& bindAddr,
				  SocketSettings const& socketSettings,
				  MembershipSettings const& settings,
				  NodeInfo selfInfo,
				  Secrets secrets,
				  std::chrono::milliseconds statsInterval,
				  bool sendLeaveOnStop,
				  InplaceVector<Address, MaxCliSeeds> const& initialSeeds)
		: _log{log}
		, _socket{io, bindAddr, socketSettings}
		, _deadlineTimer{io}
		, _statsTimer{io}
		, _startTime{std::chrono::steady_clock::now()}
		, _seal{settings.clusterId, settings.maxClockSkewMs}
		, _secrets{mv(secrets)}
		, _boundAddress{_socket.localAddress()}
		, _wantedReceiveBuffer{socketSettings.receiveBufferBytes}
		, _statsInterval{statsInterval}
		, _sendLeaveOnStop{sendLeaveOnStop} {
		// Tokens are made from this. With the same ones after a restart, recorded answers would be believed.
		std::random_device entropy{};
		auto const         rngSeed = (static_cast<uint64>(entropy()) << 32U) | entropy();
		auto maybeEngine = makeTribeEngine(selfInfo, _boundAddress, settings, rngSeed);
		if (!maybeEngine) {
			throw std::runtime_error{"Failed to allocate TribeEngine"};
		}
		_engine = maybeEngine.moveResult();
		_engine.setClock(nowMs(), wallTimeUs() / 1000U);
		_secrets.applyTo(_seal);

		for (auto const& seedAddr : initialSeeds) {
			static_cast<void>(_engine.addBootstrap(seedAddr, nowMs()));
		}
	}

	Address boundAddress() const noexcept { return _boundAddress; }

	void start() {
		_log.info("[START] node={} gen={} cluster={} bind={} maxPeers={} targetPeers={} bootstraps={} auth={} "
				  "receiveBuffer={} sendBuffer={}",
				  fmt::streamed(_engine.self().id), _engine.self().gen, _engine.model().params().clusterId.value,
				  fmt::streamed(_boundAddress),
				  _engine.model().params().maxPeers, _engine.model().params().effectiveTargetPeers(),
				  _engine.bootstraps().size(), (_seal.signingKey() != 0) ? "hmac-sha256" : "open", _socket.receiveBufferBytes(),
				  _socket.sendBufferBytes());
		if (_socket.receiveBufferBytes() < _wantedReceiveBuffer) {
			_log.warning("The system limits the receive buffer to {} bytes instead of {}. Bursts can get lost: raise "
						 "net.core.rmem_max on Linux", _socket.receiveBufferBytes(), _wantedReceiveBuffer);
		}

		startReceive();
		armStatsTimer();
		auto const out = _engine.onTick(nowMs());
		if (out) {
			executeStep(*out);
			_socket.flush();
		}
		armTimer();
	}

	/// Only for the thread that runs the IO context, or once that has ended.
	PeerNumbers numbers() const noexcept {
		return {
				.engine       = _engine.stats(),
				.socket       = _socket.counters(),
				.kernelDrops  = _socket.kernelDrops(),
				.refused      = _seal.counters(),
				.lostLogLines = _log.lostLines(),
		};
	}

	void changeSecrets(Secrets secrets) {
		auto const self = _engine.self().id;  // streamed() only keeps a reference
		if (auto const problem = secrets.findProblemAfter(_secrets); !problem.empty()) {
			_log.warning("[SECRET] node={} the secrets stay as they are: {}", fmt::streamed(self), problem);

			return;
		}
		_secrets = mv(secrets);
		_secrets.applyTo(_seal);
		_log.info("[SECRET] node={} signs={} accepts={}", fmt::streamed(self), _seal.signingKey(),
				  _secrets.accepted.text.empty() ? 0 : _secrets.accepted.number);
	}

	void stop() {
		if (_stopping) {
			return;
		}
		_stopping = true;
		_deadlineTimer.cancel();
		_statsTimer.cancel();

		if (_sendLeaveOnStop) {
			std::size_t notified = 0;
			auto const  send     = [this, &notified](StepOutput const& out) {
				executeStep(out);
				_socket.flush();
				notified += out.directives.size();
			};
			if (auto const out = _engine.leave(nowMs()); out) {
				send(*out);
			}
			// One step does not reach all peers of a large view.
			while (_engine.nextDeadlineMs()) {
				auto const out = _engine.onTick(nowMs());
				if (!out) {
					break;
				}
				send(*out);
			}
			_log.info("[LEAVE] node={} notified={}", fmt::streamed(_engine.self().id), notified);
		} else {
			_log.info("[CRASH] node={} exiting without LeaveMessage", fmt::streamed(_engine.self().id));
		}

		reportStats();
		reportTraffic();
		_socket.close();
	}

private:
	TimestampMs nowMs() const noexcept {
		auto const elapsed = std::chrono::steady_clock::now() - _startTime;

		return static_cast<TimestampMs>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
	}

	/// Microseconds since 1970.
	static uint64 wallTimeUs() noexcept {
		auto const now = std::chrono::system_clock::now().time_since_epoch();

		return static_cast<uint64>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
	}

	/// Encode a datagram into the batch of the socket. The caller has to flush it.
	void sendDatagram(SendDatagram const& dir) {
		if (dir.destination.empty()) {
			return;
		}

		auto const datagram = _seal.close(dir.message, wallTimeUs(), _socket.nextDatagram());
		if (!datagram) {
			_log.warning("Encode failed: {}", fmt::streamed(datagram.getError()));

			return;
		}

		_socket.enqueue(dir.destination, (*datagram).size());
	}

	/// What was lost, or nothing: one line for each datagram would make it worse.
	void reportLosses() {
		auto const& now     = _socket.counters();
		auto const  dropped = _socket.kernelDrops().orElse(0U);
		auto const  self    = _engine.self().id;  // streamed() only keeps a reference
		auto const  node    = fmt::streamed(self);
		if (dropped != _reportedDrops) {
			_log.warning("node={} receive buffer full, datagrams lost: {}", node, dropped - _reportedDrops);
		}
		if (now.sendBufferFull != _reported.sendBufferFull) {
			_log.warning("node={} send buffer full, datagrams not sent: {}", node,
						 now.sendBufferFull - _reported.sendBufferFull);
		}
		if (now.sendErrors != _reported.sendErrors) {
			_log.warning("node={} datagrams not sent: {}, last: {}", node, now.sendErrors - _reported.sendErrors,
						 now.lastSendError.message());
		}
		_reported      = now;
		_reportedDrops = dropped;
	}

	void reportTraffic() {
		reportLosses();
		auto const& total = _socket.counters();
		auto const  drops = _socket.kernelDrops();
		_log.info("[NET] node={} received={} receiveCalls={} receiveErrors={} oversized={} kernelDrops={} sent={} "
				  "sendCalls={} sendBufferFull={} sendErrors={} lostLogLines={}",
				  fmt::streamed(_engine.self().id), total.received, total.receiveCalls, total.receiveErrors, total.oversized,
				  drops ? std::to_string(*drops) : "unknown", total.sent, total.sendCalls, total.sendBufferFull,
				  total.sendErrors, _log.lostLines());
	}

	/// How the engine is doing. The numbers from `probes` on are totals since the start.
	void reportStats() {
		auto const  stats   = _engine.stats();
		auto const& total   = stats.counters;
		auto const& refused = _seal.counters();
		_log.info("[STATS] node={} members={} suspects={} seeds={} rumorsWaiting={} tombstones={} lhm={} probes={} "
				  "probesUnanswered={} probesFailed={} probesLate={} requestsIgnored={} "
				  "joined={} suspected={} refuted={} died={} left={} released={} "
				  "selfRefuted={} joinsSentOn={} fromFuture={} misdirected={} notAsked={} "
				  "notSigned={} unknownKey={} wrongSignature={} wrongTime={} undecodable={} rumorsDisplaced={} outputLost={}",
				  fmt::streamed(_engine.self().id), stats.members, stats.suspects, stats.seeds, stats.rumorsWaiting,
				  stats.tombstones, stats.localHealthMultiplier, total.probes, total.probesUnanswered,
				  total.probesFailed, total.probesLate, total.requestsIgnored,
				  total.joined, total.suspected, total.refuted, total.died, total.left,
				  total.released, total.selfRefuted, total.joinsSentOn, total.fromFuture,
				  total.misdirected, total.notAsked, refused.notSigned, refused.unknownKey, refused.wrongSignature,
				  refused.wrongTime, refused.undecodable,
				  total.rumorsDisplaced, total.outputLost);
	}

	void armStatsTimer() {
		if (_statsInterval.count() == 0) {
			return;
		}
		_statsTimer.expires_after(_statsInterval);
		_statsTimer.async_wait([this](asio::error_code const& ec) {
			if (ec || _stopping) {
				return;
			}
			reportStats();
			reportTraffic();
			armStatsTimer();
		});
	}

	void logEvents(StepOutput const& out) const {
		auto const self   = _engine.self().id;  // streamed() only keeps a reference
		auto const selfId = fmt::streamed(self);
		for (auto const& ev : out.events) {
			std::visit([selfId, this](auto const& e) {
				using T = std::decay_t<decltype(e)>;
				if constexpr (std::is_same_v<T, PeerJoined>) {
					_log.info("[MEMBER+] node={} peer={} addr={} members={}", selfId, fmt::streamed(e.node.id),
							  fmt::streamed(e.address), _engine.model().members().size());
				} else if constexpr (std::is_same_v<T, PeerSuspected>) {
					_log.info("[STATE] node={} peer={} Alive->Suspected confirmations={}", selfId, fmt::streamed(e.node.id),
							  e.confirmations);
				} else if constexpr (std::is_same_v<T, PeerRefuted>) {
					_log.info("[STATE] node={} peer={} Suspected->Alive gen={}", selfId, fmt::streamed(e.node.id), e.node.gen);
				} else if constexpr (std::is_same_v<T, PeerDead>) {
					_log.info("[STATE] node={} peer={} Suspected->Dead", selfId, fmt::streamed(e.node.id));
				} else if constexpr (std::is_same_v<T, PeerLeft>) {
					_log.info("[STATE] node={} peer={} Alive->Left", selfId, fmt::streamed(e.node.id));
				} else if constexpr (std::is_same_v<T, PeerRemoved>) {
					_log.info("[MEMBER-] node={} peer={} members={}", selfId, fmt::streamed(e.id),
							  _engine.model().members().size());
				} else if constexpr (std::is_same_v<T, SelfRefuted>) {
					_log.info("[REFUTE] node={} newGen={}", selfId, e.newIncarnation);
				} else if constexpr (std::is_same_v<T, ClockRefused>) {
					_log.warning("node={} {} refuses this node, as the clocks differ: the one here is {} ms ahead", selfId,
								 fmt::streamed(e.by), e.aheadMs);
				}
			}, ev);
		}
	}

	void executeStep(StepOutput const& out) {
		logEvents(out);
		for (auto const& dir : out.directives) {
			sendDatagram(std::get<SendDatagram>(dir));
		}
	}

	void armTimer() {
		if (_stopping) {
			return;
		}

		auto const maybeDeadline = _engine.nextDeadlineMs();
		if (!maybeDeadline) {
			_armedDeadline = none;
			_deadlineTimer.cancel();

			return;
		}
		// Setting a timer takes system calls, and most datagrams do not change the deadline.
		if (_armedDeadline && *_armedDeadline == *maybeDeadline) {
			return;
		}
		_armedDeadline = *maybeDeadline;

		auto const targetTime = _startTime + std::chrono::milliseconds{*maybeDeadline};
		_deadlineTimer.expires_at(targetTime);
		_deadlineTimer.async_wait([this](asio::error_code const& ec) {
			if (ec || _stopping) {
				return;
			}

			_armedDeadline = none;
			auto const out = _engine.onTick(nowMs());
			if (out) {
				executeStep(*out);
				_socket.flush();
			}
			armTimer();
		});
	}

	void startReceive() {
		_socket.asyncWaitReadable([this](asio::error_code const& ec) {
			if (_stopping || ec == asio::error::operation_aborted) {
				return;
			}
			if (ec) {
				_log.warning("Waiting for datagrams failed: {}", ec.message());
			}

			receiveBatches();
			startReceive();
		});
	}

	void receiveBatches() {
		for (std::size_t i = 0; i < MaxBatchesInARow; ++i) {
			auto const now   = nowMs();
			_engine.setClock(now, wallTimeUs() / 1000U);
			auto const count = _socket.receive([this, now](Address const& source, MemoryView datagram) {
				onDatagram(now, source, datagram);
			});
			_socket.flush();
			if (count < DatagramSocket::BatchSize) {
				break;
			}
		}
		armTimer();
	}

	void onDatagram(TimestampMs now, Address const& srcAddr, MemoryView payload) {
		auto const maybeOpened = _seal.open(payload, wallTimeUs());
		if (!maybeOpened) {
			return;  // Counted by the seal: a line in the log for each would let anybody fill it
		}
		auto const& message = (*maybeOpened).message;

		if (std::holds_alternative<ConnectResponseRedirect>(message)) {
			auto const& redir = std::get<ConnectResponseRedirect>(message);
			_log.info("[REDIRECT] node={} from={} alt={}", fmt::streamed(_engine.self().id), fmt::streamed(srcAddr),
					  fmt::streamed(redir.altAddress));
		}

		auto const out = _engine.onMessage(now, srcAddr, *maybeOpened);
		if (out) {
			executeStep(*out);
		}
	}

private:
	logq::Log&                            _log;
	DatagramSocket                        _socket;
	asio::steady_timer                    _deadlineTimer;
	asio::steady_timer                    _statsTimer;
	std::chrono::steady_clock::time_point _startTime;
	Seal                                  _seal;
	Secrets                               _secrets;
	TribeEngine                           _engine;
	Address                               _boundAddress{};
	Optional<TimestampMs>                 _armedDeadline{};
	SocketCounters                        _reported{};
	uint32                                _reportedDrops{0};
	uint32                                _wantedReceiveBuffer{0};
	std::chrono::milliseconds             _statsInterval;
	bool                                  _sendLeaveOnStop{true};
	bool                                  _stopping{false};
};

}  // anonymous namespace


int
main(int argc, char const* argv[]) {
	using clime::Parser;

	PeerConfig  config{};
	std::string configStorage;

	// Pre-scan --config so CLI flags always override config file values.
	for (int i = 1; i + 1 < argc; ++i) {
		StringView const arg{argv[i]};
		if (arg == StringView{"-c"} || arg == StringView{"--config"}) {
			config.configFile = StringView{argv[i + 1]};
			if (!loadConfigFile(config.configFile, configStorage, config)) {
				return EXIT_FAILURE;
			}
			break;
		}
	}

	auto addSeedOption = [&config](Optional<StringView> const& val, Parser::Context const&) -> Optional<Error> {
		if (!val) {
			return tribe::makeError(TribeError::InvalidAddress, "--seed requires ip:port");
		}
		auto maybeAddr = tryParseAddress(*val);
		if (!maybeAddr) {
			return maybeAddr.moveError();
		}
		if (auto res = config.seeds.push_back(*maybeAddr); !res) {
			return tribe::makeError(TribeError::CapacityExceeded, "too many --seed entries");
		}

		return none;
	};

	auto idOption = [&config](Optional<StringView> const& val, Parser::Context const&) -> Optional<Error> {
		auto maybeId = tryParseNodeID(val.orElse(StringView{}));
		if (!maybeId) {
			return maybeId.moveError();
		}
		config.nodeId = *maybeId;

		return none;
	};

	auto const action = Parser{"Run a partial-view SWIM + Lifeguard tribe peer over Asio UDP"}
								.options({
										Parser::printHelp(),
										Parser::printVersion("tribe_peer", AppVersion),
										{{"c", "config"}, "Optional libkvic .cfg file (CLI flags override)",
										 &config.configFile},
										{{"g", "cluster-id"}, "Cluster / group identifier (default: 1)",
										 &config.clusterId},
										{{"i", "id"}, "Id of the node, 1 to 32 hexadecimal digits (default: a random one)",
										 Parser::ArgumentValue::Required, idOption},
										{{"G", "gen"}, "Starting incarnation (0 = milliseconds since 1970, default: 0)",
										 &config.generation},
										{{"b", "bind"}, "Local UDP bind endpoint ip:port (default: 127.0.0.1:0)",
										 &config.bindText},
										{{"K", "cluster-secret"}, "Optional secret of the cluster. Other users of the computer can "
																  "see it here: better put it into the config file",
										 &config.clusterSecret},
										{{"s", "seed"}, "Seed peer endpoint ip:port (repeatable)",
										 Parser::ArgumentValue::Required, addSeedOption},
										{{"p", "max-peers"}, "Partial-view max peers capacity (default: 8)",
										 &config.maxPeers},
										{{"T", "target-peers"}, "Proactive outbound join target <= max-peers (default: 6)",
										 &config.targetPeers},
										{{"m", "max-seeds"}, "Passive seed table capacity (default: 16)",
										 &config.maxSeeds},
										{{"t", "probe-interval-ms"}, "Base SWIM probe period in ms (default: 500)",
										 &config.probeIntervalMs},
										{{"a", "ack-timeout-ms"}, "Base probe ACK timeout in ms (default: 200)",
										 &config.ackTimeoutMs},
										{{"k", "sample"}, "Peer samples piggybacked per message (default: 3)",
										 &config.samplingRate},
										{{"R", "receive-buffer"}, "Bytes of the socket's receive buffer, 0 = system default "
																  "(default: 4 MiB)",
										 &config.socket.receiveBufferBytes},
										{{"S", "send-buffer"}, "Bytes of the socket's send buffer, 0 = system default "
															   "(default: 1 MiB)",
										 &config.socket.sendBufferBytes},
										{{"B", "batch-calls"}, "Receive and send many datagrams with one system call, "
															   "if the system can (default: true)",
										 &config.socket.useBatchCalls},
										{{"r", "allow-redirect"}, "Redirect joins when at peer capacity",
										 &config.allowRedirect},
										{{"P", "promiscuous"}, "Accept discovered/redirected/sampled seeds",
										 &config.promiscuous},
										{{"j", "allow-join"}, "Accept incoming join requests", &config.allowJoin},
										{{"d", "duration-ms"}, "Auto-exit after N ms (0 = until signal)",
										 &config.durationMs},
										{{"I", "stats-interval-ms"}, "Log metrics and losses every N ms (0 = only at the "
																	 "end, default: 10000)",
										 &config.statsIntervalMs},
										{{"o", "telemetry"}, "Send metrics by OTLP over HTTP to a collector on this "
															 "computer, such as http://127.0.0.1:4318",
										 &config.telemetry},
										{{"O", "telemetry-interval"}, "Seconds from one time to the next, 1 to 3600 "
																	  "(default: 15)",
										 &config.telemetryInterval},
										{{"C", "no-leave"}, "Exit without sending LeaveMessage (simulate crash)",
										 &config.noLeave},
								})
								.parseDetailed(argc, argv);

	if (!action) {
		auto const& error = action.getError();
		if (!error.cause) {
			return EXIT_SUCCESS;
		}
		std::cerr << "Invalid argument at index " << error.index << ": " << error.cause << '\n';

		return EXIT_FAILURE;
	}

	if (config.nodeId == NodeID{}) {
		config.nodeId = makeRandomId();
	}

	auto const maybeBind = tryParseAddress(config.bindText);
	if (!maybeBind) {
		std::cerr << "Invalid --bind address '" << config.bindText << "': " << maybeBind.getError() << '\n';

		return EXIT_FAILURE;
	}

	Secrets const secrets{config};
	if (auto const problem = secrets.findProblem(); !problem.empty()) {
		std::cerr << "Invalid secrets: " << problem << '\n';

		return EXIT_FAILURE;
	}

	std::optional<metriq::Collector> collector{};
	if (!config.telemetry.empty()) {
		collector = metriq::parseCollector({config.telemetry.data(), config.telemetry.size()});
		if (!collector) {
			std::cerr << "Invalid --telemetry '" << config.telemetry << "': it has to be http:// and an address of this "
						 "computer, such as http://127.0.0.1:4318\n";

			return EXIT_FAILURE;
		}
	}
	if (config.telemetryInterval != 0) {
		if (!collector || config.telemetryInterval > metriq::Collector::MaxInterval) {
			std::cerr << "Invalid --telemetry-interval " << config.telemetryInterval << ": it has to be from 1 to "
					  << metriq::Collector::MaxInterval << ", and has no effect without --telemetry\n";

			return EXIT_FAILURE;
		}
		(*collector).interval = static_cast<uint16>(config.telemetryInterval);
	}

	auto const settings = MembershipSettings{
			.clusterId             = GroupID{.value = config.clusterId},
			.maxPeers              = config.maxPeers,
			.targetPeers           = config.targetPeers,
			.maxSeeds              = config.maxSeeds,
			.maxBootstraps         = MaxCliSeeds,
			.probeIntervalMs       = config.probeIntervalMs,
			.ackTimeoutMs          = config.ackTimeoutMs,
			.suspicionMult         = config.suspicionMult,
			.suspicionMaxMult      = config.suspicionMaxMult,
			.indirectProbeCount    = config.indirectProbes,
			.seedRetryMs           = config.seedRetryMs,
			.maxBootstrapBackoffMs = config.maxBootstrapBackoffMs,
			.samplingRate          = config.samplingRate,
			.isPromiscuous         = config.promiscuous,
			.allowedToJoin         = config.allowJoin,
			.allowedRedirect       = config.allowRedirect,
	};

	auto const startGen = [&config]() noexcept -> uint64 {
		if (config.generation > 0U) {
			return config.generation;
		}
		auto const sinceEpoch = std::chrono::system_clock::now().time_since_epoch();

		return static_cast<uint64>(std::chrono::duration_cast<std::chrono::milliseconds>(sinceEpoch).count());
	}();

	try {
		// Before the node, so that it outlives it. Nobody waits for whoever reads it.
		logq::Log        log{{.descriptor = 1}};
		asio::io_context io{};
		AsioTribeNode    node{
				io,
				log,
				*maybeBind,
				config.socket,
				settings,
				NodeInfo{.id = config.nodeId, .gen = startGen},
				secrets,
				std::chrono::milliseconds{config.statsIntervalMs},
				!config.noLeave,
				config.seeds,
		};

		asio::signal_set reload{io};
#ifdef SIGHUP
		reload.add(SIGHUP);
#endif
		// Reads the file again, for the secrets. The ones on the command line can not be changed.
		std::function<void()> const awaitReload = [&] {
			reload.async_wait([&](asio::error_code const& ec, int) {
				if (ec) {
					return;
				}
				PeerConfig  changed{};
				std::string storage{};
				if (config.configFile.empty() || !loadConfigFile(config.configFile, storage, changed)) {
					log.warning("[SECRET] there is no config file that could be read again");
				} else {
					node.changeSecrets(Secrets{changed});  // All else in the file only counts at the start
				}
				awaitReload();
			});
		};
#ifdef SIGHUP
		awaitReload();
#endif

		asio::signal_set signals{io, SIGINT, SIGTERM};
		signals.async_wait([&node, &reload](asio::error_code const& ec, int) {
			if (!ec) {
				reload.cancel();
				node.stop();
			}
		});

		asio::steady_timer durationTimer{io};
		if (config.durationMs > 0) {
			durationTimer.expires_after(std::chrono::milliseconds{config.durationMs});
			durationTimer.async_wait([&node, &signals, &reload](asio::error_code const& ec) {
				if (!ec) {
					signals.cancel();
					reload.cancel();
					node.stop();
				}
			});
		}

		node.start();

		std::optional<PeerTelemetry> telemetry{};
		if (collector) {
			auto const host    = asio::ip::host_name();
			auto const address = node.boundAddress();
			telemetry.emplace(*collector,
							  metriq::Resource{
									  .service  = "tribe_peer",
									  .version  = std::format("{}.{}.{}", AppVersion.majorNumber, AppVersion.minorNumber,
															  AppVersion.patchNumber),
									  .instance = fmt::format("{}/{}/{}/{}", host, config.clusterId,
															  fmt::streamed(config.nodeId), address.port),
									  .host     = host,
							  },
							  log, io, [&node]() noexcept { return node.numbers(); });
			log.info("Sending metrics to {}", (*collector).name());
		}
		io.run();
	} catch (std::exception const& ex) {
		std::cerr << "Fatal error: " << ex.what() << '\n';

		return EXIT_FAILURE;
	}

	return EXIT_SUCCESS;
}
