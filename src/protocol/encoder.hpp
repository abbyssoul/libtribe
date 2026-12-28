/*
*  Copyright 2019 Ivan Ryabov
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
 * libtribe: Wire Encoder
 *	@file		src/protocol/encoder.hpp
 *	@brief		Internal fallible binary encoder helpers
 ******************************************************************************/
#pragma once
#ifndef TRIBE_PROTOCOL_ENCODER_HPP
#define TRIBE_PROTOCOL_ENCODER_HPP

#include "tribe/protocol/gossip.hpp"

#include <solace/byteWriter.hpp>
#include <solace/result.hpp>


namespace tribe {

class Encoder {
public:
	constexpr explicit Encoder(Solace::ByteWriter& dest) noexcept
		: _dest{dest}
	{}

	Encoder(Encoder const&) = delete;
	Encoder& operator= (Encoder const&) = delete;

	Solace::ByteWriter& writer() noexcept { return _dest; }

	[[nodiscard]] Solace::Result<void, Solace::Error> write(Solace::uint8 value) noexcept;
	[[nodiscard]] Solace::Result<void, Solace::Error> write(Solace::uint16 value) noexcept;
	[[nodiscard]] Solace::Result<void, Solace::Error> write(Solace::uint32 value) noexcept;
	[[nodiscard]] Solace::Result<void, Solace::Error> write(Solace::uint64 value) noexcept;
	[[nodiscard]] Solace::Result<void, Solace::Error> write(Solace::StringView str) noexcept;
	[[nodiscard]] Solace::Result<void, Solace::Error> write(Solace::MemoryView data) noexcept;
	[[nodiscard]] Solace::Result<void, Solace::Error> write(NodeID id) noexcept;
	[[nodiscard]] Solace::Result<void, Solace::Error> write(NodeInfo node) noexcept;
	[[nodiscard]] Solace::Result<void, Solace::Error> write(Address const& addr) noexcept;
	[[nodiscard]] Solace::Result<void, Solace::Error> write(Error error) noexcept;
	[[nodiscard]] Solace::Result<void, Solace::Error> write(GossipItem const& item) noexcept;
	[[nodiscard]] Solace::Result<void, Solace::Error> write(GossipList const& list) noexcept;
	[[nodiscard]] Solace::Result<void, Solace::Error> write(PeerSample const& sample) noexcept;
	[[nodiscard]] Solace::Result<void, Solace::Error> write(SampleList const& list) noexcept;

private:
	Solace::ByteWriter& _dest;
};

}  // End of namespace tribe
#endif  // TRIBE_PROTOCOL_ENCODER_HPP
