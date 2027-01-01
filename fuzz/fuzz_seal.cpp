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
 * libtribe Fuzz Targets
 *	@file		fuzz/fuzz_seal.cpp
 *	@brief		Fuzz tribe::Seal: nothing is read without a right signature, and no change goes unnoticed
 ******************************************************************************/
#include "fuzz_common.hpp"

#include "tribe/protocol/seal.hpp"

#include <solace/stringView.hpp>

#include <array>
#include <cstddef>
#include <cstdint>


using namespace Solace;
using namespace tribe;
using namespace tribe::fuzz;


namespace /* anonymous */ {

constexpr GroupID Cluster{.value = 42};

Seal
makeMember() noexcept {
	Seal seal{Cluster};
	check(seal.addKey(1, StringView{"old secret"}.view()).isOk());
	check(seal.addKey(2, StringView{"new secret"}.view()).isOk());
	check(seal.signWith(2).isOk());

	return seal;
}

}  // anonymous namespace


extern "C" int
LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size) {
	constexpr std::size_t MaxDatagramInput = 2048;
	if (size > MaxDatagramInput) {
		return 0;
	}

	// The input says when it was sent, if it is long enough for a header.
	uint64                stamp   = 0;
	constexpr std::size_t StampAt = 40;
	for (std::size_t i = 0; i < sizeof(stamp) && size >= StampAt + sizeof(stamp); ++i) {
		stamp |= static_cast<uint64>(data[StampAt + i]) << (8U * i);
	}

	// 1. Nobody without the secret gets anything past a member, whatever it sends.
	auto const raw    = asBytes(data, size);
	auto       member = makeMember();
	check(member.open(raw, stamp).isError());

	// 2. Without a secret, whatever is a message is read. It can then be signed, and is read the same by a member.
	Seal       open{Cluster};
	auto const plain = open.open(raw, stamp);
	if (!plain) {
		return 0;
	}
	check((*plain).trust == SenderTrust::ClusterMember);
	auto const& message = (*plain).message;

	std::array<byte, Gossip::MaxMessageSize> buffer{};
	auto const closed = member.close(message, stamp, wrapMemory(buffer.data(), buffer.size()));
	check(closed.isOk());
	auto const datagram = *closed;
	check(datagram.size() <= Gossip::MaxMessageSize);

	auto const again = member.open(datagram, stamp);
	check(again.isOk());
	check((*again).header.key == 2U);
	check((*again).header.from == (*plain).header.from);
	check((*again).message.index() == message.index());

	// 3. One changed bit, at a place that the input chooses, or a missing end: both are noticed.
	auto const choice = static_cast<std::size_t>(data[size - 1]) | (static_cast<std::size_t>(data[size / 2U]) << 8U);
	auto const bit    = choice % (datagram.size() * 8U);
	buffer[bit / 8U]  = static_cast<byte>(buffer[bit / 8U] ^ (1U << (bit % 8U)));
	check(member.open(datagram, stamp).isError());
	buffer[bit / 8U] = static_cast<byte>(buffer[bit / 8U] ^ (1U << (bit % 8U)));
	check(member.open(datagram.slice(0, static_cast<MemoryView::size_type>(choice % datagram.size())), stamp).isError());
	check(member.open(datagram, stamp).isOk());

	return 0;
}
