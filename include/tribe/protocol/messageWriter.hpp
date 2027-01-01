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
 * libtribe: Gossip Message Writer
 *	@file		tribe/protocol/messageWriter.hpp
 *	@brief		Zero-allocation encoder for versioned gossip protocol datagrams
 ******************************************************************************/
#pragma once
#ifndef TRIBE_PROTOCOL_MESSAGEWRITER_HPP
#define TRIBE_PROTOCOL_MESSAGEWRITER_HPP

#include "tribe/protocol/broadcast.hpp"
#include "tribe/protocol/gossip.hpp"

#include <solace/byteWriter.hpp>
#include <solace/result.hpp>


namespace tribe {

/**
 * Allocation-free gossip message writer that serializes messages directly into a caller-owned ByteWriter.
 */
class MessageWriter {
public:
	/// @param stamp When the messages are sent: microseconds since 1970, or 0 to leave it open.
	/// @param key Number of the secret that the messages are signed with afterwards, see Seal. 0: they are not.
	constexpr explicit MessageWriter(Solace::ByteWriter& dest,
									 GroupID clusterId = {},
									 Solace::uint64 stamp = 0,
									 Solace::uint8 key = 0) noexcept
		: _writer{dest}
		, _clusterId{clusterId}
		, _stamp{stamp}
		, _key{key}
	{}

	constexpr Solace::ByteWriter&       writer() noexcept { return _writer; }
	constexpr Solace::ByteWriter const& writer() const noexcept { return _writer; }
	constexpr GroupID                   clusterId() const noexcept { return _clusterId; }

	[[nodiscard]] Solace::Result<void, Error> write(BroadcastMessage const& message) noexcept;
	[[nodiscard]] Solace::Result<void, Error> write(ConnectRequest const& message) noexcept;
	[[nodiscard]] Solace::Result<void, Error> write(ConnectResponseAck const& message) noexcept;
	[[nodiscard]] Solace::Result<void, Error> write(ConnectResponseRedirect const& message) noexcept;
	[[nodiscard]] Solace::Result<void, Error> write(ConnectResponseRejected const& message) noexcept;
	[[nodiscard]] Solace::Result<void, Error> write(PingMessage const& message) noexcept;
	[[nodiscard]] Solace::Result<void, Error> write(PingRequestMessage const& message) noexcept;
	[[nodiscard]] Solace::Result<void, Error> write(AckMessage const& message) noexcept;
	[[nodiscard]] Solace::Result<void, Error> write(RelayedAckMessage const& message) noexcept;
	[[nodiscard]] Solace::Result<void, Error> write(NackMessage const& message) noexcept;
	[[nodiscard]] Solace::Result<void, Error> write(LeaveMessage const& message) noexcept;
	[[nodiscard]] Solace::Result<void, Error> write(DisconnectMessage const& message) noexcept;
	[[nodiscard]] Solace::Result<void, Error> write(Message const& message) noexcept;

private:
	[[nodiscard]] Solace::Result<void, Error> writeHeader(Gossip::MessageType type, NodeID from, NodeID to) noexcept;

	Solace::ByteWriter& _writer;
	GroupID             _clusterId{};
	Solace::uint64      _stamp{0};
	Solace::uint8       _key{0};
};

}  // End of namespace tribe
#endif  // TRIBE_PROTOCOL_MESSAGEWRITER_HPP
