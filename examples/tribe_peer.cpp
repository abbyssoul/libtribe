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
#include "hmacSha256.hpp"

#include "tribe/ostream.hpp"
#include "tribe/protocol/messageParser.hpp"
#include "tribe/protocol/messageWriter.hpp"
#include "tribe/tribe.hpp"

#include <clime/parser.hpp>
#include <kvic/kvic.hpp>
#include <solace/byteBuffer.hpp>
#include <solace/inplaceVector.hpp>
#include <solace/output_utils.hpp>
#include <solace/version.hpp>

#include <asio/io_context.hpp>
#include <asio/signal_set.hpp>
#include <asio/steady_timer.hpp>

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>


using namespace Solace;
using namespace tribe;
using namespace tribe::example;


namespace /* anonymous */ {

Version const         AppVersion{0, 1, 0};
constexpr std::size_t MaxCliSeeds       = 16;

/// Batches to receive before timers and signals get their turn.
constexpr std::size_t MaxBatchesInARow  = 4;
/// Time between two looks at what the socket lost.
constexpr std::chrono::seconds LossReportPeriod{10};

/// Driver-owned configuration loaded from optional libkvic .cfg file and overridden by libclime CLI flags.
struct PeerConfig {
	StringView                          configFile{};
	uint32                              clusterId{1};
	uint32                              nodeId{1};
	uint32                              generation{0};  ///< 0 => seed from Unix wall-clock seconds.
	StringView                          bindText{"127.0.0.1:0"};
	StringView                          clusterSecret{};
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
	if (auto v = cfg.getAs<uint32>("node-id"); v)          { config.nodeId = *v; }
	if (auto v = cfg.get("bind"); v)                       { config.bindText = *v; }
	if (auto v = cfg.get("cluster-secret"); v)             { config.clusterSecret = *v; }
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


class AsioTribeNode {
public:
	AsioTribeNode(asio::io_context& io,
				  Address const& bindAddr,
				  SocketSettings const& socketSettings,
				  MembershipSettings const& settings,
				  NodeInfo selfInfo,
				  StringView clusterSecret,
				  bool sendLeaveOnStop,
				  InplaceVector<Address, MaxCliSeeds> const& initialSeeds)
		: _socket{io, bindAddr, socketSettings}
		, _deadlineTimer{io}
		, _lossTimer{io}
		, _startTime{std::chrono::steady_clock::now()}
		, _clusterId{settings.clusterId}
		, _clusterSecret{clusterSecret}
		, _boundAddress{_socket.localAddress()}
		, _wantedReceiveBuffer{socketSettings.receiveBufferBytes}
		, _sendLeaveOnStop{sendLeaveOnStop} {
		auto const rngSeed = (static_cast<uint64>(selfInfo.id.value) << 32U) ^ _boundAddress.port ^ 0x517CC1B727220A95ULL;
		auto maybeEngine = makeTribeEngine(selfInfo, _boundAddress, settings, rngSeed);
		if (!maybeEngine) {
			throw std::runtime_error{"Failed to allocate TribeEngine"};
		}
		_engine = maybeEngine.moveResult();

		for (auto const& seedAddr : initialSeeds) {
			static_cast<void>(_engine.addBootstrap(seedAddr, nowMs()));
		}
	}

	Address boundAddress() const noexcept { return _boundAddress; }

	void start() {
		std::cout << "[START] node=" << _engine.self().id.value
				  << " gen=" << _engine.self().gen
				  << " cluster=" << _clusterId.value
				  << " bind=" << _boundAddress
				  << " maxPeers=" << _engine.model().params().maxPeers
				  << " targetPeers=" << _engine.model().params().effectiveTargetPeers()
				  << " bootstraps=" << _engine.bootstraps().size()
				  << " auth=" << (_clusterSecret.empty() ? "open" : "hmac-sha256")
				  << " receiveBuffer=" << _socket.receiveBufferBytes()
				  << " sendBuffer=" << _socket.sendBufferBytes()
				  << std::endl;
		if (_socket.receiveBufferBytes() < _wantedReceiveBuffer) {
			std::cerr << "[WARN] The system limits the receive buffer to " << _socket.receiveBufferBytes()
					  << " bytes instead of " << _wantedReceiveBuffer
					  << ". Bursts can get lost: raise net.core.rmem_max on Linux\n";
		}

		startReceive();
		armLossTimer();
		auto const out = _engine.onTick(nowMs());
		if (out) {
			executeStep(*out);
			_socket.flush();
		}
		armTimer();
	}

	void stop() {
		if (_stopping) {
			return;
		}
		_stopping = true;
		_deadlineTimer.cancel();
		_lossTimer.cancel();

		if (_sendLeaveOnStop) {
			auto const out = _engine.leave(nowMs());
			if (out) {
				executeStep(*out);
				_socket.flush();
				std::cout << "[LEAVE] node=" << _engine.self().id.value
						  << " notified=" << (*out).directives.size() << std::endl;
			}
		} else {
			std::cout << "[CRASH] node=" << _engine.self().id.value
					  << " exiting without LeaveMessage" << std::endl;
		}

		reportTraffic();
		_socket.close();
	}

private:
	TimestampMs nowMs() const noexcept {
		auto const elapsed = std::chrono::steady_clock::now() - _startTime;

		return static_cast<TimestampMs>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
	}

	/// Encode a datagram into the batch of the socket. The caller has to flush it.
	void sendDatagram(SendDatagram const& dir) {
		if (dir.destination.empty()) {
			return;
		}

		auto          buffer = _socket.nextDatagram();
		ByteWriter    writer{buffer};
		MessageWriter msgWriter{writer, _clusterId};
		if (auto const res = msgWriter.write(dir.message); !res) {
			std::cerr << "[WARN] Encode failed: " << res.getError() << '\n';

			return;
		}

		if (!_clusterSecret.empty()) {
			auto const tag = computeHmacSha256(_clusterSecret.view(), writer.viewWritten());
			if (auto const res = writer.write(tag.data()); !res) {
				std::cerr << "[WARN] Failed to append HMAC tag: " << res.getError() << '\n';

				return;
			}
		}

		_socket.enqueue(dir.destination, writer.viewWritten().size());
	}

	/// What was lost, or nothing: one line for each datagram would make it worse.
	void reportLosses() {
		auto const& now     = _socket.counters();
		auto const  dropped = _socket.kernelDrops().orElse(0U);
		if (dropped != _reportedDrops) {
			std::cerr << "[WARN] node=" << _engine.self().id.value
					  << " receive buffer full, datagrams lost: " << (dropped - _reportedDrops) << '\n';
		}
		if (now.sendBufferFull != _reported.sendBufferFull) {
			std::cerr << "[WARN] node=" << _engine.self().id.value << " send buffer full, datagrams not sent: "
					  << (now.sendBufferFull - _reported.sendBufferFull) << '\n';
		}
		if (now.sendErrors != _reported.sendErrors) {
			std::cerr << "[WARN] node=" << _engine.self().id.value << " datagrams not sent: "
					  << (now.sendErrors - _reported.sendErrors) << ", last: " << now.lastSendError.message() << '\n';
		}
		_reported      = now;
		_reportedDrops = dropped;
	}

	void reportTraffic() {
		reportLosses();
		auto const& total = _socket.counters();
		std::cout << "[NET] node=" << _engine.self().id.value
				  << " received=" << total.received
				  << " receiveCalls=" << total.receiveCalls
				  << " receiveErrors=" << total.receiveErrors
				  << " oversized=" << total.oversized
				  << " kernelDrops=";
		if (auto const drops = _socket.kernelDrops(); drops) {
			std::cout << *drops;
		} else {
			std::cout << "unknown";
		}
		std::cout << " sent=" << total.sent
				  << " sendCalls=" << total.sendCalls
				  << " sendBufferFull=" << total.sendBufferFull
				  << " sendErrors=" << total.sendErrors << std::endl;
	}

	void armLossTimer() {
		_lossTimer.expires_after(LossReportPeriod);
		_lossTimer.async_wait([this](asio::error_code const& ec) {
			if (ec || _stopping) {
				return;
			}
			reportLosses();
			armLossTimer();
		});
	}

	void logEvents(StepOutput const& out) const {
		auto const selfId = _engine.self().id.value;
		for (auto const& ev : out.events) {
			std::visit([selfId, this](auto const& e) {
				using T = std::decay_t<decltype(e)>;
				if constexpr (std::is_same_v<T, PeerJoined>) {
					std::cout << "[MEMBER+] node=" << selfId
							  << " peer=" << e.node.id.value
							  << " addr=" << e.address
							  << " members=" << _engine.model().members().size() << std::endl;
				} else if constexpr (std::is_same_v<T, PeerSuspected>) {
					std::cout << "[STATE] node=" << selfId
							  << " peer=" << e.node.id.value
							  << " Alive->Suspected confirmations=" << e.confirmations << std::endl;
				} else if constexpr (std::is_same_v<T, PeerRefuted>) {
					std::cout << "[STATE] node=" << selfId
							  << " peer=" << e.node.id.value
							  << " Suspected->Alive gen=" << e.node.gen << std::endl;
				} else if constexpr (std::is_same_v<T, PeerDead>) {
					std::cout << "[STATE] node=" << selfId
							  << " peer=" << e.node.id.value
							  << " Suspected->Dead" << std::endl;
				} else if constexpr (std::is_same_v<T, PeerLeft>) {
					std::cout << "[STATE] node=" << selfId
							  << " peer=" << e.node.id.value
							  << " Alive->Left" << std::endl;
				} else if constexpr (std::is_same_v<T, PeerRemoved>) {
					std::cout << "[MEMBER-] node=" << selfId
							  << " peer=" << e.id.value
							  << " members=" << _engine.model().members().size() << std::endl;
				} else if constexpr (std::is_same_v<T, SelfRefuted>) {
					std::cout << "[REFUTE] node=" << selfId
							  << " newGen=" << e.newIncarnation << std::endl;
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
				std::cerr << "[WARN] waiting for datagrams failed: " << ec.message() << '\n';
			}

			receiveBatches();
			startReceive();
		});
	}

	void receiveBatches() {
		for (std::size_t i = 0; i < MaxBatchesInARow; ++i) {
			auto const now   = nowMs();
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
		SenderTrust trust = SenderTrust::ClusterMember;

		if (!_clusterSecret.empty()) {
			if (payload.size() <= HmacTagSize) {
				trust = SenderTrust::Untrusted;
			} else {
				auto const bodyLen  = payload.size() - HmacTagSize;
				auto const bodyView = payload.slice(0, bodyLen);
				auto const recvTag  = payload.slice(bodyLen, payload.size());
				auto const expected = computeHmacSha256(_clusterSecret.view(), bodyView);
				trust               = constantTimeEquals(recvTag, expected.data())
						? SenderTrust::ClusterMember
						: SenderTrust::Untrusted;
				payload             = bodyView;
			}
		}

		ByteReader reader{payload};
		auto const maybeMsg = _parser.parse(reader, _clusterId);
		if (!maybeMsg) {
			return;
		}

		if (std::holds_alternative<ConnectResponseRedirect>(*maybeMsg)) {
			auto const& redir = std::get<ConnectResponseRedirect>(*maybeMsg);
			std::cout << "[REDIRECT] node=" << _engine.self().id.value
					  << " from=" << srcAddr
					  << " alt=" << redir.altAddress << std::endl;
		}

		auto const out = _engine.onMessage(now, srcAddr, *maybeMsg, trust);
		if (out) {
			executeStep(*out);
		}
	}

private:
	DatagramSocket                        _socket;
	asio::steady_timer                    _deadlineTimer;
	asio::steady_timer                    _lossTimer;
	std::chrono::steady_clock::time_point _startTime;
	GroupID                               _clusterId{};
	StringView                            _clusterSecret{};
	TribeEngine                           _engine;
	MessageParser                         _parser{};
	Address                               _boundAddress{};
	Optional<TimestampMs>                 _armedDeadline{};
	SocketCounters                        _reported{};
	uint32                                _reportedDrops{0};
	uint32                                _wantedReceiveBuffer{0};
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

	auto const action = Parser{"Run a partial-view SWIM + Lifeguard tribe peer over Asio UDP"}
								.options({
										Parser::printHelp(),
										Parser::printVersion("tribe_peer", AppVersion),
										{{"c", "config"}, "Optional libkvic .cfg file (CLI flags override)",
										 &config.configFile},
										{{"g", "cluster-id"}, "Cluster / group identifier (default: 1)",
										 &config.clusterId},
										{{"i", "id"}, "Numeric node identifier (default: 1)", &config.nodeId},
										{{"G", "gen"}, "Starting incarnation (0 = Unix epoch seconds, default: 0)",
										 &config.generation},
										{{"b", "bind"}, "Local UDP bind endpoint ip:port (default: 127.0.0.1:0)",
										 &config.bindText},
										{{"K", "cluster-secret"}, "Optional shared HMAC-SHA256 cluster secret",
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

	auto const maybeBind = tryParseAddress(config.bindText);
	if (!maybeBind) {
		std::cerr << "Invalid --bind address '" << config.bindText << "': " << maybeBind.getError() << '\n';

		return EXIT_FAILURE;
	}

	auto const settings = MembershipSettings{
			.clusterId             = GroupID{.value = config.clusterId},
			.maxPeers              = config.maxPeers,
			.targetPeers           = config.targetPeers,
			.maxSeeds              = config.maxSeeds,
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

	auto const startGen = [&config]() noexcept -> uint32 {
		if (config.generation > 0U) {
			return config.generation;
		}
		auto const nowSec = std::chrono::duration_cast<std::chrono::seconds>(
				std::chrono::system_clock::now().time_since_epoch()).count();

		return (nowSec > 0) ? static_cast<uint32>(nowSec) : 1U;
	}();

	try {
		asio::io_context io{};
		AsioTribeNode    node{
				io,
				*maybeBind,
				config.socket,
				settings,
				NodeInfo{.id = {.value = config.nodeId}, .gen = startGen},
				config.clusterSecret,
				!config.noLeave,
				config.seeds,
		};

		asio::signal_set signals{io, SIGINT, SIGTERM};
		signals.async_wait([&node](asio::error_code const& ec, int) {
			if (!ec) {
				node.stop();
			}
		});

		asio::steady_timer durationTimer{io};
		if (config.durationMs > 0) {
			durationTimer.expires_after(std::chrono::milliseconds{config.durationMs});
			durationTimer.async_wait([&node, &signals](asio::error_code const& ec) {
				if (!ec) {
					signals.cancel();
					node.stop();
				}
			});
		}

		node.start();
		io.run();
	} catch (std::exception const& ex) {
		std::cerr << "Fatal error: " << ex.what() << '\n';

		return EXIT_FAILURE;
	}

	return EXIT_SUCCESS;
}
