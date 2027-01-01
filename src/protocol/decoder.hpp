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
 * libtribe: Wire Decoder
 *	@file		src/protocol/decoder.hpp
 *	@brief		Internal value-returning binary decoder helpers
 ******************************************************************************/
#pragma once
#ifndef TRIBE_PROTOCOL_DECODER_HPP
#define TRIBE_PROTOCOL_DECODER_HPP

#include "tribe/protocol/gossip.hpp"

#include <solace/byteReader.hpp>
#include <solace/error.hpp>
#include <solace/result.hpp>


namespace tribe {

class Decoder {
public:
	constexpr explicit Decoder(Solace::ByteReader& src) noexcept
		: _src{src}
	{}

	Decoder(Decoder const&) = delete;
	Decoder& operator= (Decoder const&) = delete;

	[[nodiscard]] Solace::Result<Solace::uint8, Solace::Error>      readUInt8() noexcept;
	[[nodiscard]] Solace::Result<Solace::uint16, Solace::Error>     readUInt16() noexcept;
	[[nodiscard]] Solace::Result<Solace::uint32, Solace::Error>     readUInt32() noexcept;
	[[nodiscard]] Solace::Result<Solace::uint64, Solace::Error>     readUInt64() noexcept;
	[[nodiscard]] Solace::Result<NodeID, Solace::Error>             readNodeID() noexcept;
	[[nodiscard]] Solace::Result<NodeInfo, Solace::Error>           readNodeInfo() noexcept;
	[[nodiscard]] Solace::Result<Address, Solace::Error>            readAddress() noexcept;
	/// An empty address is valid here.
	[[nodiscard]] Solace::Result<Address, Solace::Error>            readOptionalAddress() noexcept;
	[[nodiscard]] Solace::Result<GossipItem, Solace::Error>         readGossipItem() noexcept;
	[[nodiscard]] Solace::Result<GossipList, Solace::Error>         readGossipList() noexcept;
	[[nodiscard]] Solace::Result<PeerSample, Solace::Error>         readPeerSample() noexcept;
	[[nodiscard]] Solace::Result<SampleList, Solace::Error>         readSampleList() noexcept;

private:
	/// Check once that the next @p size bytes are there, and go on behind them.
	/// @return The first of them, or nullptr if some are missing.
	Solace::byte const* take(Solace::ByteReader::size_type size) noexcept;

	Solace::ByteReader& _src;
};

}  // End of namespace tribe
#endif  // TRIBE_PROTOCOL_DECODER_HPP
