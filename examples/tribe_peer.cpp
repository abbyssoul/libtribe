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
 * libtribe Example: Asio UDP Peer Node
 *	@file		examples/tribe_peer.cpp
 *	@brief		Live partial-view SWIM peer using standalone Asio and libclime
 ******************************************************************************/
#include "tribe/ostream.hpp"
#include "tribe/protocol/messageParser.hpp"
#include "tribe/protocol/messageWriter.hpp"
#include "tribe/tribe.hpp"

#include <clime/parser.hpp>
#include <solace/byteBuffer.hpp>
#include <solace/inplaceVector.hpp>
#include <solace/output_utils.hpp>
#include <solace/uuid.hpp>
#include <solace/version.hpp>

#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <asio/signal_set.hpp>
#include <asio/steady_timer.hpp>

#include <array>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>


using namespace Solace;
using namespace tribe;


namespace /* anonymous */ {

Version const         AppVersion{0, 1, 0};
constexpr std::size_t MaxCliSeeds      = 16;
constexpr std::size_t MaxTrackedPeers  = 128;

/// All CLI configuration options for tribe_peer.
struct PeerConfig {
	uint32                               nodeId{1};
	StringView                           bindText{"127.0.0.1:0"};
	uint32                               maxPeers{8};
	uint32                               maxSeeds{16};
	uint32                               samplingRate{3};
	uint32                               intervalMs{1000};
	float32                              decayRate{0.3f};
	uint16                               peerTtl{5};
	uint16                               seedTtl{10};
	uint32                               durationMs{0};
	bool                                 allowRedirect{false};
	bool                                 promiscuous{false};
	bool                                 allowJoin{true};
	bool                                 noLeave{false};
	InplaceVector<Address, MaxCliSeeds>  seeds{};
};

struct MemberSnapshot {
	NodeID      id{};
	Address     address{};
	Peer::State state{Peer::State::Alive};
};

using SnapshotList = InplaceVector<MemberSnapshot, MaxTrackedPeers>;


char const*
stateName(Peer::State state) noexcept {
	switch (state) {
	case Peer::State::Alive:     return "Alive";
	case Peer::State::Suspected: return "Suspected";
	case Peer::State::Dead:      return "Dead";
	}

	return "Unknown";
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


class AsioTribeNode {
public:
	AsioTribeNode(asio::io_context& io,
				  Address const& bindAddr,
				  TribeModel&& model,
				  uint32 intervalMs,
				  bool sendLeaveOnStop)
		: _socket{io}
		, _tickTimer{io}
		, _model{mv(model)}
		, _intervalMs{intervalMs}
		, _sendLeaveOnStop{sendLeaveOnStop} {
		auto const ep = toAsioEndpoint(bindAddr);
		_socket.open(ep.protocol());
		_socket.set_option(asio::ip::udp::socket::reuse_address(true));
		_socket.bind(ep);
		_boundAddress = fromAsioEndpoint(_socket.local_endpoint());
	}

	Address boundAddress() const noexcept { return _boundAddress; }

	void start() {
		std::cout << "[START] node=" << _model.self().id.value
				  << " bind=" << _boundAddress
				  << " maxPeers=" << _model.params().maxPeers
				  << " seeds=" << _model.seeds().size()
				  << " redirect=" << (_model.params().allowedRedirect ? "on" : "off")
				  << " promiscuous=" << (_model.params().isPromiscuous ? "on" : "off")
				  << std::endl;

		startReceive();
		scheduleTick(true);
	}

	void stop() {
		if (_stopping) {
			return;
		}
		_stopping = true;
		_tickTimer.cancel();

		if (_sendLeaveOnStop) {
			std::array<UpdateEffect::Reply, MaxTrackedPeers> leaveBuf{};
			auto const count = buildLeaveMessages(_model, arrayView(leaveBuf.data(), leaveBuf.size()));
			for (std::size_t i = 0; i < count; ++i) {
				sendReply(leaveBuf[i]);
			}
			std::cout << "[LEAVE] node=" << _model.self().id.value
					  << " notified=" << count << std::endl;
		} else {
			std::cout << "[CRASH] node=" << _model.self().id.value
					  << " exiting without LeaveMessage" << std::endl;
		}

		asio::error_code ec;
		_socket.close(ec);
	}

private:
	void sendReply(UpdateEffect::Reply const& reply) {
		if (reply.address.empty()) {
			return;
		}

		ByteBuffer<Gossip::MaxMessageSize> outBuf{};
		ByteWriter                         writer{outBuf};
		MessageWriter                      msgWriter{writer};
		if (auto const res = msgWriter.write(reply.message); !res) {
			std::cerr << "[WARN] Failed to encode outbound message: " << res.getError() << '\n';

			return;
		}

		auto const       written = outBuf.data();
		asio::error_code ec;
		_socket.send_to(asio::buffer(written.dataAddress(), written.size()), toAsioEndpoint(reply.address), 0, ec);
		if (ec) {
			std::cerr << "[WARN] send_to(" << reply.address << ") failed: " << ec.message() << '\n';
		}
	}

	SnapshotList captureSnapshot() const noexcept {
		SnapshotList snap{};
		for (auto const& entry : _model.members()) {
			if (snap.full()) {
				break;
			}
			static_cast<void>(snap.emplace_back(MemberSnapshot{
					.id      = entry.id,
					.address = entry.peer.address,
					.state   = entry.peer.liveness.state,
			}));
		}

		return snap;
	}

	void reportDiff(SnapshotList const& before) const {
		auto const findIn = [](SnapshotList const& list, NodeID id) noexcept -> MemberSnapshot const* {
			for (auto const& item : list) {
				if (item.id == id) {
					return &item;
				}
			}

			return nullptr;
		};

		// Added or transitioned members.
		for (auto const& entry : _model.members()) {
			auto const* prev = findIn(before, entry.id);
			if (!prev) {
				std::cout << "[MEMBER+] node=" << _model.self().id.value
						  << " peer=" << entry.id.value
						  << " addr=" << entry.peer.address
						  << " members=" << _model.members().size() << std::endl;
			} else if (prev->state != entry.peer.liveness.state) {
				std::cout << "[STATE] node=" << _model.self().id.value
						  << " peer=" << entry.id.value
						  << " " << stateName(prev->state) << "->" << stateName(entry.peer.liveness.state)
						  << std::endl;
			}
		}

		// Removed / expired members.
		for (auto const& prev : before) {
			if (_model.findMember(prev.id).isNone()) {
				std::cout << "[MEMBER-] node=" << _model.self().id.value
						  << " peer=" << prev.id.value
						  << " addr=" << prev.address
						  << " members=" << _model.members().size() << std::endl;
			}
		}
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
		ByteReader reader{_rxBuf};
		auto const maybeMsg = _parser.parse(reader);
		if (!maybeMsg) {
			std::cerr << "[WARN] Dropped invalid datagram from " << srcAddr << ": " << maybeMsg.getError() << '\n';

			return;
		}

		if (std::holds_alternative<ConnectResponseRedirect>(*maybeMsg)) {
			auto const& redir = std::get<ConnectResponseRedirect>(*maybeMsg);
			std::cout << "[REDIRECT] node=" << _model.self().id.value
					  << " from=" << srcAddr
					  << " alt=" << redir.altAddress << std::endl;
		}

		auto const before      = captureSnapshot();
		auto const nextToken   = makeSeedToken(makeRandomUUID());
		auto const maybeEffect = handleMessage(_model, *maybeMsg, srcAddr, nextToken);
		if (!maybeEffect) {
			std::cerr << "[WARN] handleMessage failed: " << maybeEffect.getError() << '\n';

			return;
		}

		reportDiff(before);

		for (auto const& reply : (*maybeEffect).messages) {
			sendReply(reply);
		}
	}

	void scheduleTick(bool immediate) {
		if (_stopping) {
			return;
		}

		auto const delay = immediate ? std::chrono::milliseconds{10} : std::chrono::milliseconds{_intervalMs};
		_tickTimer.expires_after(delay);
		_tickTimer.async_wait([this](asio::error_code const& ec) {
			if (ec || _stopping) {
				return;
			}

			auto const before      = captureSnapshot();
			auto const maybeEffect = tick(_model, _intervalMs, _tickIndex++);
			if (maybeEffect) {
				reportDiff(before);
				for (auto const& reply : (*maybeEffect).messages) {
					sendReply(reply);
				}
			}

			scheduleTick(false);
		});
	}

private:
	asio::ip::udp::socket              _socket;
	asio::steady_timer                 _tickTimer;
	TribeModel                         _model;
	MessageParser                      _parser{};
	Address                            _boundAddress{};
	ByteBuffer<Gossip::MaxMessageSize> _rxBuf{};
	asio::ip::udp::endpoint            _rxSender{};
	uint32                             _intervalMs{1000};
	uint64                             _tickIndex{0};
	bool                               _sendLeaveOnStop{true};
	bool                               _stopping{false};
};

}  // anonymous namespace


int
main(int argc, char const* argv[]) {
	using clime::Parser;

	PeerConfig config{};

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

	auto const action = Parser{"Run a partial-view SWIM tribe peer over Asio UDP"}
								.options({
										Parser::printHelp(),
										Parser::printVersion("tribe_peer", AppVersion),
										{{"i", "id"}, "Numeric node identifier (default: 1)", &config.nodeId},
										{{"b", "bind"}, "Local UDP bind endpoint ip:port (default: 127.0.0.1:0)",
										 &config.bindText},
										{{"s", "seed"}, "Seed peer endpoint ip:port (repeatable)",
										 Parser::ArgumentValue::Required, addSeedOption},
										{{"p", "max-peers"}, "Partial-view peer table capacity (default: 8)",
										 &config.maxPeers},
										{{"m", "max-seeds"}, "Seed table capacity (default: 16)", &config.maxSeeds},
										{{"k", "sample"}, "Peers sampled per tick (default: 3)", &config.samplingRate},
										{{"t", "interval-ms"}, "Protocol tick interval in ms (default: 1000)",
										 &config.intervalMs},
										{{"D", "decay-rate"}, "Liveness decay rate per second (default: 0.3)",
										 &config.decayRate},
										{{"l", "ttl"}, "Peer liveness TTL ticks (default: 5)", &config.peerTtl},
										{{"S", "seed-ttl"}, "Seed retry TTL ticks (default: 10)", &config.seedTtl},
										{{"r", "allow-redirect"}, "Redirect joins when at peer capacity",
										 &config.allowRedirect},
										{{"P", "promiscuous"}, "Accept discovered and redirected seeds",
										 &config.promiscuous},
										{{"j", "allow-join"}, "Accept incoming join requests (default: true)",
										 &config.allowJoin},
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
			.peerInfoDecayTimeMs = config.intervalMs,
			.peerInfoDecayRate   = config.decayRate,
			.seedTtl             = config.seedTtl,
			.ttl                 = config.peerTtl,
			.isPromiscuous       = config.promiscuous,
			.allowedToJoin       = config.allowJoin,
			.allowedRedirect     = config.allowRedirect,
			.maxPeers            = config.maxPeers,
			.maxSeeds            = config.maxSeeds,
			.samplingRate        = config.samplingRate,
	};

	auto maybeModel = makeTribeModel(NodeInfo{.id = NodeID{.value = config.nodeId}, .gen = 1}, settings);
	if (!maybeModel) {
		std::cerr << "Failed to allocate TribeModel: " << maybeModel.getError() << '\n';

		return EXIT_FAILURE;
	}

	auto model = maybeModel.moveResult();
	for (auto const& seedAddr : config.seeds) {
		if (auto const res = model.addSeed(seedAddr, makeSeedToken(makeRandomUUID())); !res) {
			std::cerr << "Failed to add seed " << seedAddr << ": " << res.getError() << '\n';

			return EXIT_FAILURE;
		}
	}

	try {
		asio::io_context io{};
		AsioTribeNode    node{io, *maybeBind, mv(model), config.intervalMs, !config.noLeave};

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
