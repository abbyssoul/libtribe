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
#include "tribe/ostream.hpp"
#include "tribe/protocol/messageParser.hpp"
#include "tribe/protocol/messageWriter.hpp"
#include "tribe/tribe.hpp"

#include <clime/parser.hpp>
#include <kvic/kvic.hpp>
#include <solace/byteBuffer.hpp>
#include <solace/hashing/sha2.hpp>
#include <solace/inplaceVector.hpp>
#include <solace/output_utils.hpp>
#include <solace/version.hpp>

#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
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


namespace /* anonymous */ {

Version const         AppVersion{0, 1, 0};
constexpr std::size_t MaxCliSeeds       = 16;
constexpr std::size_t HmacTagSize       = 32;
constexpr std::size_t MaxWireDatagram   = Gossip::MaxMessageSize + HmacTagSize;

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
	bool                                allowRedirect{true};
	bool                                promiscuous{true};
	bool                                allowJoin{true};
	bool                                noLeave{false};
	InplaceVector<Address, MaxCliSeeds> seeds{};
};


/// Compute RFC 2104 HMAC-SHA256 over @p payload using @p key (using libsolace's built-in Sha256).
ByteBuffer<HmacTagSize>
computeHmacSha256(MemoryView key, MemoryView payload) {
	constexpr std::size_t BlockSize = 64;
	byte                  keyBlock[BlockSize]{};

	if (key.size() > BlockSize) {
		hashing::Sha256 kh;
		kh.update(key);
		auto const digest = kh.digest();
		for (std::size_t i = 0; i < HmacTagSize; ++i) {
			keyBlock[i] = digest.view()[i];
		}
	} else {
		for (std::size_t i = 0; i < key.size(); ++i) {
			keyBlock[i] = key[i];
		}
	}

	byte ipad[BlockSize]{};
	byte opad[BlockSize]{};
	for (std::size_t i = 0; i < BlockSize; ++i) {
		ipad[i] = static_cast<byte>(keyBlock[i] ^ 0x36U);
		opad[i] = static_cast<byte>(keyBlock[i] ^ 0x5CU);
	}

	hashing::Sha256 inner;
	inner.update(wrapMemory(ipad, BlockSize));
	inner.update(payload);
	auto const innerDigest = inner.digest();

	hashing::Sha256 outer;
	outer.update(wrapMemory(opad, BlockSize));
	outer.update(innerDigest.view());
	auto const outerDigest = outer.digest();

	return ByteBuffer<HmacTagSize>{outerDigest.view()};
}


bool
constantTimeEquals(MemoryView lhs, MemoryView rhs) noexcept {
	if (lhs.size() != rhs.size()) {
		return false;
	}
	byte diff = 0;
	for (MemoryView::size_type i = 0; i < lhs.size(); ++i) {
		diff |= static_cast<byte>(lhs[i] ^ rhs[i]);
	}

	return diff == 0;
}


asio::ip::udp::endpoint
toAsioEndpoint(Address const& addr) {
	if (addr.isIPv6()) {
		asio::ip::address_v6::bytes_type raw{};
		for (std::size_t i = 0; i < Address::IPv6Length; ++i) {
			raw[i] = addr.bytes[i];
		}

		return {asio::ip::make_address_v6(raw), addr.port};
	}

	asio::ip::address_v4::bytes_type raw{};
	for (std::size_t i = 0; i < Address::IPv4Length; ++i) {
		raw[i] = addr.bytes[i];
	}

	return {asio::ip::make_address_v4(raw), addr.port};
}


Address
fromAsioEndpoint(asio::ip::udp::endpoint const& ep) noexcept {
	auto const ip = ep.address();
	if (ip.is_v6()) {
		auto const raw = ip.to_v6().to_bytes();
		byte       octets[Address::IPv6Length]{};
		for (std::size_t i = 0; i < Address::IPv6Length; ++i) {
			octets[i] = raw[i];
		}

		return makeIPv6Address(octets, ep.port());
	}

	auto const raw = ip.to_v4().to_bytes();

	return makeIPv4Address(raw[0], raw[1], raw[2], raw[3], ep.port());
}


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
				  MembershipSettings const& settings,
				  NodeInfo selfInfo,
				  StringView clusterSecret,
				  bool sendLeaveOnStop,
				  InplaceVector<Address, MaxCliSeeds> const& initialSeeds)
		: _socket{io}
		, _deadlineTimer{io}
		, _startTime{std::chrono::steady_clock::now()}
		, _clusterId{settings.clusterId}
		, _clusterSecret{clusterSecret}
		, _sendLeaveOnStop{sendLeaveOnStop} {
		auto const ep = toAsioEndpoint(bindAddr);
		_socket.open(ep.protocol());
		_socket.set_option(asio::ip::udp::socket::reuse_address(true));
		_socket.bind(ep);
		_boundAddress = fromAsioEndpoint(_socket.local_endpoint());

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
				  << std::endl;

		startReceive();
		auto const out = _engine.onTick(nowMs());
		if (out) {
			executeStep(*out);
		}
		armTimer();
	}

	void stop() {
		if (_stopping) {
			return;
		}
		_stopping = true;
		_deadlineTimer.cancel();

		if (_sendLeaveOnStop) {
			auto const out = _engine.leave(nowMs());
			if (out) {
				executeStep(*out);
				std::cout << "[LEAVE] node=" << _engine.self().id.value
						  << " notified=" << (*out).directives.size() << std::endl;
			}
		} else {
			std::cout << "[CRASH] node=" << _engine.self().id.value
					  << " exiting without LeaveMessage" << std::endl;
		}

		asio::error_code ec;
		_socket.close(ec);
	}

private:
	TimestampMs nowMs() const noexcept {
		auto const elapsed = std::chrono::steady_clock::now() - _startTime;

		return static_cast<TimestampMs>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
	}

	void sendDatagram(SendDatagram const& dir) {
		if (dir.destination.empty()) {
			return;
		}

		ByteBuffer<MaxWireDatagram> outBuf{};
		ByteWriter                  writer{outBuf};
		MessageWriter               msgWriter{writer, _clusterId};
		if (auto const res = msgWriter.write(dir.message); !res) {
			std::cerr << "[WARN] Encode failed: " << res.getError() << '\n';

			return;
		}

		if (!_clusterSecret.empty()) {
			auto const tag = computeHmacSha256(_clusterSecret.view(), outBuf.data());
			if (auto const res = writer.write(tag.data()); !res) {
				std::cerr << "[WARN] Failed to append HMAC tag: " << res.getError() << '\n';

				return;
			}
		}

		auto const       written = outBuf.data();
		asio::error_code ec;
		_socket.send_to(asio::buffer(written.dataAddress(), written.size()),
						toAsioEndpoint(dir.destination), 0, ec);
		if (ec) {
			std::cerr << "[WARN] send_to(" << dir.destination << ") failed: " << ec.message() << '\n';
		}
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
			_deadlineTimer.cancel();

			return;
		}

		auto const targetTime = _startTime + std::chrono::milliseconds{*maybeDeadline};
		_deadlineTimer.expires_at(targetTime);
		_deadlineTimer.async_wait([this](asio::error_code const& ec) {
			if (ec || _stopping) {
				return;
			}

			auto const out = _engine.onTick(nowMs());
			if (out) {
				executeStep(*out);
			}
			armTimer();
		});
	}

	void startReceive() {
		auto rxView = _rxBuf.storage();
		_socket.async_receive_from(
				asio::buffer(rxView.dataAddress(), rxView.size()),
				_rxSender,
				[this](asio::error_code const& ec, std::size_t bytesReceived) {
					if (ec) {
						if (!_stopping && ec != asio::error::operation_aborted) {
							std::cerr << "[WARN] receive error: " << ec.message() << '\n';
							startReceive();
						}

						return;
					}

					onDatagram(fromAsioEndpoint(_rxSender), bytesReceived);
					if (!_stopping) {
						startReceive();
					}
				});
	}

	void onDatagram(Address const& srcAddr, std::size_t bytesReceived) {
		_rxBuf.resetSize(bytesReceived);
		auto        payload = _rxBuf.data();
		SenderTrust trust   = SenderTrust::ClusterMember;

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

		auto const out = _engine.onMessage(nowMs(), srcAddr, *maybeMsg, trust);
		if (out) {
			executeStep(*out);
		}
		armTimer();
	}

private:
	asio::ip::udp::socket                 _socket;
	asio::steady_timer                    _deadlineTimer;
	std::chrono::steady_clock::time_point _startTime;
	GroupID                               _clusterId{};
	StringView                            _clusterSecret{};
	TribeEngine                           _engine;
	MessageParser                         _parser{};
	Address                               _boundAddress{};
	ByteBuffer<MaxWireDatagram>           _rxBuf{};
	asio::ip::udp::endpoint               _rxSender{};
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
