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
 * libtribe Fuzz Seed Corpus Generator
 *	@file		fuzz/fuzz_corpus_gen.cpp
 *	@brief		Generate valid seed inputs for fuzz_address, fuzz_protocol, fuzz_engine
 ******************************************************************************/
#include "tribe/protocol/gossip.hpp"
#include "tribe/protocol/messageWriter.hpp"

#include <solace/byteBuffer.hpp>
#include <solace/byteWriter.hpp>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>


using namespace Solace;
using namespace tribe;


namespace /* anonymous */ {

void
writeFile(std::filesystem::path const& path, void const* data, std::size_t size) {
	std::ofstream out{path, std::ios::binary | std::ios::trunc};
	if (!out) {
		std::cerr << "Failed to write seed file: " << path << '\n';
		std::exit(EXIT_FAILURE);
	}
	out.write(static_cast<char const*>(data), static_cast<std::streamsize>(size));
}

std::vector<byte>
encodeMessage(Message const& msg, GroupID clusterId) {
	ByteBuffer<Gossip::MaxMessageSize> buf{};
	ByteWriter                         writer{buf};
	MessageWriter                      msgWriter{writer, clusterId};
	auto const                         res = msgWriter.write(msg);
	if (!res) {
		std::cerr << "Failed to encode corpus seed message\n";
		std::exit(EXIT_FAILURE);
	}

	auto const        written = buf.data();
	std::vector<byte> out(written.size());
	for (MemoryView::size_type i = 0; i < written.size(); ++i) {
		out[i] = written[i];
	}

	return out;
}

void
generateAddressSeeds(std::filesystem::path const& dir) {
	std::filesystem::create_directories(dir);
	std::vector<std::string> const samples{
			"127.0.0.1:5670",
			"0.0.0.0:0",
			"255.255.255.255:65535",
			"192.168.50.183:10000",
			"[::1]:5670",
			"[::]:0",
			"[fe80::1]:8080",
			"[2001:db8:85a3::8a2e:370:7334]:65535",
			"[::ffff:192.0.2.128]:443",
			"not-an-address",
			"127.0.0.1:99999",
			"[::1]",
	};

	for (std::size_t i = 0; i < samples.size(); ++i) {
		writeFile(dir / ("addr_" + std::to_string(i)), samples[i].data(), samples[i].size());
	}
}

std::vector<std::pair<std::string, std::vector<byte>>>
buildProtocolPackets(GroupID clusterId) {
	auto const addr4 = makeIPv4Address(10, 0, 0, 2, 5670);
	auto const addrB = makeIPv4Address(10, 0, 0, 3, 5671);
	Address    addr6{.family = AddressFamily::IPv6, .port = 5672};
	addr6.bytes[0]  = 0xFDU;
	addr6.bytes[15] = 0x05U;

	constexpr uint64 Token = 0x1122334455667788U;

	GossipList gossip{};
	static_cast<void>(gossip.push_back(GossipItem{
			.kind    = GossipKind::Alive,
			.node    = NodeInfo{.id = {2}, .gen = 3},
			.from    = NodeID{.low = 2},
			.address = addr4,
	}));
	static_cast<void>(gossip.push_back(GossipItem{
			.kind = GossipKind::Suspect,
			.node = NodeInfo{.id = {1}, .gen = 1},
			.from = NodeID{.low = 3},
	}));
	static_cast<void>(gossip.push_back(GossipItem{
			.kind = GossipKind::Dead,
			.node = NodeInfo{.id = {4}, .gen = 2},
			.from = NodeID{.low = 2},
	}));
	static_cast<void>(gossip.push_back(GossipItem{
			.kind = GossipKind::Left,
			.node = NodeInfo{.id = {5}, .gen = 1},
			.from = NodeID{.low = 5},
	}));

	SampleList samples{};
	static_cast<void>(samples.push_back(PeerSample{
			.node    = NodeInfo{.id = {3}, .gen = 2},
			.address = addrB,
			.age     = 0,
	}));
	static_cast<void>(samples.push_back(PeerSample{
			.node    = NodeInfo{.id = {6}, .gen = 1},
			.address = addr6,
			.age     = 4,
	}));

	std::vector<std::pair<std::string, Message>> const msgs{
			{"join_req", ConnectRequest{
					.nodeInfo  = NodeInfo{.id = {2}, .gen = 1},
					.token     = Token,
					.address   = addr4,
					.toAddress = addrB,
			}},
			{"join_ack", ConnectResponseAck{
					.token     = Token,
					.self      = NodeInfo{.id = {3}, .gen = 2},
					.peerCount = 4,
					.capacity  = 8,
					.sample    = samples,
			}},
			{"join_redirect", ConnectResponseRedirect{
					.from       = NodeID{.low = 3},
					.to         = NodeID{.low = 2},
					.token      = Token,
					.altAddress = addrB,
					.reason     = JoinRefusal::Overloaded,
			}},
			{"join_rejected", ConnectResponseRejected{
					.from         = NodeID{.low = 3},
					.to           = NodeID{.low = 2},
					.token        = Token,
					.reason       = JoinRefusal::Forbidden,
					.retryAfterMs = 500,
			}},
			{"ping", PingMessage{
					.seqNo    = 7,
					.origin   = NodeInfo{.id = {2}, .gen = 2},
					.targetId = NodeID{.low = 1},
					.gossip   = gossip,
					.sample   = samples,
			}},
			{"ping_req", PingRequestMessage{
					.seqNo         = 8,
					.origin        = NodeInfo{.id = {2}, .gen = 2},
					.to            = NodeID{.low = 1},
					.targetId      = NodeID{.low = 3},
					.targetAddress = addrB,
					.gossip        = gossip,
			}},
			{"ack", AckMessage{
					.seqNo     = 7,
					.responder = NodeInfo{.id = {2}, .gen = 2},
					.to        = NodeID{.low = 1},
					.gossip    = gossip,
					.sample    = samples,
			}},
			{"relayed_ack", RelayedAckMessage{
					.seqNo     = 7,
					.from      = NodeID{.low = 2},
					.to        = NodeID{.low = 1},
					.responder = NodeInfo{.id = {3}, .gen = 2},
					.gossip    = gossip,
			}},
			{"nack", NackMessage{.seqNo = 8, .from = NodeID{.low = 2}, .to = NodeID{.low = 1}, .targetId = NodeID{.low = 3}}},
			{"leave", LeaveMessage{.nodeInfo = NodeInfo{.id = {2}, .gen = 1}, .to = NodeID{.low = 1}}},
			{"disconnect", DisconnectMessage{
					.nodeInfo   = NodeInfo{.id = {2}, .gen = 1},
					.to         = NodeID{.low = 1},
					.altAddress = addrB,
			}},
			{"broadcast", BroadcastMessage{.nodeInfo = NodeInfo{.id = {9}, .gen = 1}}},
	};

	std::vector<std::pair<std::string, std::vector<byte>>> packets;
	packets.reserve(msgs.size());
	for (auto const& [name, msg] : msgs) {
		packets.emplace_back(name, encodeMessage(msg, clusterId));
	}

	return packets;
}

void
generateProtocolAndEngineSeeds(std::filesystem::path const& protoDir,
							   std::filesystem::path const& sealDir,
							   std::filesystem::path const& engineDir) {
	std::filesystem::create_directories(protoDir);
	std::filesystem::create_directories(sealDir);
	std::filesystem::create_directories(engineDir);

	auto const packets = buildProtocolPackets(GroupID{.value = 42});
	for (auto const& [name, bytes] : packets) {
		writeFile(protoDir / name, bytes.data(), bytes.size());
		writeFile(sealDir / name, bytes.data(), bytes.size());
	}

	// Build multi-step fuzz_engine scripts that combine packets, ticks, untrusted probes, and leave.
	auto const appendPacketOp = [](std::vector<byte>& script, byte op, byte arg, std::vector<byte> const& pkt) {
		script.push_back(op);
		script.push_back(arg);
		script.push_back(static_cast<byte>(pkt.size() & 0xFFU));
		script.push_back(static_cast<byte>((pkt.size() >> 8U) & 0xFFU));
		script.insert(script.end(), pkt.begin(), pkt.end());
	};

	for (std::size_t idx = 0; idx < packets.size(); ++idx) {
		std::vector<byte> script{0x02, 0x01, 0x1F, static_cast<byte>(idx + 1U)};
		// First untrusted, then trusted, then deadline tick.
		appendPacketOp(script, 0x00, 0x01, packets[idx].second);
		appendPacketOp(script, 0x01, 0x01, packets[idx].second);
		script.push_back(0x02);
		script.push_back(0x80);
		writeFile(engineDir / ("step_" + packets[idx].first), script.data(), script.size());
	}

	// Combined full-lifecycle script exercising join -> ping -> ping_req -> ack -> nack -> disconnect -> leave.
	std::vector<byte> full{0x01, 0x00, 0x1F, 0x2A};
	for (auto const& [name, bytes] : packets) {
		(void)name;
		appendPacketOp(full, 0x01, 0x01, bytes);
		full.push_back(0x02);
		full.push_back(0x80);
	}
	full.push_back(0x03);
	full.push_back(0x80);  // leave()
	writeFile(engineDir / "full_lifecycle", full.data(), full.size());
}

}  // anonymous namespace


int
main(int argc, char const* argv[]) {
	if (argc != 2) {
		std::cerr << "Usage: " << argv[0] << " <output-seeds-dir>\n";

		return EXIT_FAILURE;
	}

	std::filesystem::path const root{argv[1]};
	generateAddressSeeds(root / "address");
	generateProtocolAndEngineSeeds(root / "protocol", root / "seal", root / "engine");

	return EXIT_SUCCESS;
}
