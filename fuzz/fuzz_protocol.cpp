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
 * libtribe Fuzz Target: Wire Protocol Parser & Writer
 *	@file		fuzz/fuzz_protocol.cpp
 *	@brief		Fuzz MessageParser and MessageWriter on arbitrary UDP datagrams
 ******************************************************************************/
#include "fuzz_common.hpp"

#include "tribe/protocol/messageParser.hpp"
#include "tribe/protocol/messageWriter.hpp"

#include <solace/byteBuffer.hpp>
#include <solace/byteReader.hpp>
#include <solace/byteWriter.hpp>

#include <cstddef>
#include <cstdint>


using namespace Solace;
using namespace tribe;
using namespace tribe::fuzz;


extern "C" int
LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size) {
	constexpr std::size_t MaxDatagramInput = 2048;
	if (size > MaxDatagramInput) {
		return 0;
	}

	auto const    raw = asBytes(data, size);
	MessageParser parser{};

	// 1. Exercise cluster-filtered parse path on arbitrary bytes.
	{
		ByteReader filteredReader{raw};
		static_cast<void>(parser.parse(filteredReader, GroupID{.value = 1}));
	}

	// 2. Exercise full envelope decode on arbitrary bytes.
	ByteReader reader{raw};
	auto       maybeEnvelope = parser.parseEnvelope(reader);
	if (!maybeEnvelope) {
		return 0;
	}

	auto const& env      = *maybeEnvelope;
	auto const  consumed = reader.position();
	check(consumed <= raw.size());

	// 3. Verify tiny-buffer writes fail cleanly without out-of-bounds access.
	{
		ByteBuffer<8> tiny{};
		ByteWriter    tinyWriter{tiny};
		MessageWriter tinyMsgWriter{tinyWriter, env.header.clusterId, env.header.stamp};
		static_cast<void>(tinyMsgWriter.write(env.message));
	}

	// 4. A decoded message that fit inside MaxMessageSize must round-trip cleanly through MessageWriter.
	if (consumed <= Gossip::MaxMessageSize) {
		ByteBuffer<Gossip::MaxMessageSize> reencoded{};
		ByteWriter                         writer{reencoded};
		MessageWriter                      msgWriter{writer, env.header.clusterId, env.header.stamp};
		auto const                         writeRes = msgWriter.write(env.message);
		check(writeRes.isOk());

		auto const written = reencoded.data();
		check(written.size() <= Gossip::MaxMessageSize);

		ByteReader reparseReader{written};
		auto const reparsed = parser.parseEnvelope(reparseReader);
		check(reparsed.isOk());
		check(reparseReader.position() == written.size());
		check((*reparsed).header.clusterId == env.header.clusterId);
		check((*reparsed).header.from == env.header.from);
		check((*reparsed).header.stamp == env.header.stamp);
		check((*reparsed).message.index() == env.message.index());

		// Canonical idempotence: re-encoding the re-parsed message must produce identical bytes.
		ByteBuffer<Gossip::MaxMessageSize> canonical{};
		ByteWriter                         canonWriter{canonical};
		MessageWriter                      canonMsgWriter{canonWriter, env.header.clusterId, env.header.stamp};
		check(canonMsgWriter.write((*reparsed).message).isOk());
		check(canonical.data() == written);
	}

	return 0;
}
