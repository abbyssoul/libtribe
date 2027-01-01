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
 * libtribe: Gossip Message Parser
 *	@file		tribe/protocol/messageParser.hpp
 *	@brief		Zero-allocation decoder for versioned gossip protocol datagrams
 ******************************************************************************/
#pragma once
#ifndef TRIBE_PROTOCOL_MESSAGEPARSER_HPP
#define TRIBE_PROTOCOL_MESSAGEPARSER_HPP

#include "tribe/protocol/gossip.hpp"

#include <solace/byteReader.hpp>
#include <solace/result.hpp>


namespace tribe {

/**
 * Allocation-free gossip message parser.
 *
 * Bytes after the last field of a message are left in the reader, and are not an error: a later version may add fields.
 */
struct MessageParser {

	/// Parse and validate the leading wire message header (version, type, clusterId).
	[[nodiscard]]
	Solace::Result<Gossip::MessageHeader, Error> parseMessageHeader(Solace::ByteReader& src) const noexcept;

	/// Parse the fields after a header. Its ids belong to the message too.
	[[nodiscard]]
	Solace::Result<Message, Error> parseBody(Gossip::MessageHeader const& header, Solace::ByteReader& src) const noexcept;

	/// Parse a complete gossip datagram into an Envelope without allocating memory.
	[[nodiscard]]
	Solace::Result<Envelope, Error> parseEnvelope(Solace::ByteReader& src) const noexcept;

	/// Parse a gossip datagram verifying it belongs to @p expectedCluster.
	[[nodiscard]]
	Solace::Result<Message, Error> parse(Solace::ByteReader& src, GroupID expectedCluster = {}) const noexcept;
};

}  // End of namespace tribe
#endif  // TRIBE_PROTOCOL_MESSAGEPARSER_HPP
