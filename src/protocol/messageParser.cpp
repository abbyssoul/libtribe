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
 *	@file		src/protocol/messageParser.cpp
 *	@brief		Zero-allocation gossip wire decoder implementation
 ******************************************************************************/
#include "tribe/protocol/messageParser.hpp"

#include "decoder.hpp"
#include "tribe/errorDomain.hpp"

#include <solace/utils.hpp>


using namespace Solace;
using namespace tribe;


namespace /* anonymous */ {

Result<Message, Error>
parseJoinRequest(ByteReader& reader) noexcept {
	Decoder decoder{reader};

	auto maybeInfo = decoder.readNodeInfo();
	if (!maybeInfo) {
		return maybeInfo.moveError();
	}

	auto maybeToken = decoder.readMemoryView();
	if (!maybeToken) {
		return maybeToken.moveError();
	}

	auto maybeAuth = decoder.readMemoryView();
	if (!maybeAuth) {
		return maybeAuth.moveError();
	}

	return Ok(Message{ConnectRequest{.nodeInfo = *maybeInfo, .token = *maybeToken, .auth = *maybeAuth}});
}


Result<Message, Error>
parseJoinAck(ByteReader& reader) noexcept {
	Decoder decoder{reader};

	auto maybeToken = decoder.readMemoryView();
	if (!maybeToken) {
		return maybeToken.moveError();
	}

	auto maybeSelf = decoder.readNodeInfo();
	if (!maybeSelf) {
		return maybeSelf.moveError();
	}

	return Ok(Message{ConnectResponseAck{.token = *maybeToken, .self = *maybeSelf}});
}


Result<Message, Error>
parseJoinRedirect(ByteReader& reader) noexcept {
	Decoder decoder{reader};

	auto maybeAddr = decoder.readAddress();
	if (!maybeAddr) {
		return maybeAddr.moveError();
	}

	auto maybeReason = decoder.readError();
	if (!maybeReason) {
		return maybeReason.moveError();
	}

	return Ok(Message{ConnectResponseRedirect{.altAddress = *maybeAddr, .reason = (*maybeReason).value}});
}


Result<Message, Error>
parseConnectRejected(ByteReader& reader) noexcept {
	Decoder decoder{reader};

	auto maybeReason = decoder.readError();
	if (!maybeReason) {
		return maybeReason.moveError();
	}

	return Ok(Message{ConnectResponseRejected{.reason = (*maybeReason).value}});
}


Result<Message, Error>
parseLeaveMessage(ByteReader& reader) noexcept {
	Decoder decoder{reader};

	auto maybeInfo = decoder.readNodeInfo();
	if (!maybeInfo) {
		return maybeInfo.moveError();
	}

	auto maybeToken = decoder.readMemoryView();
	if (!maybeToken) {
		return maybeToken.moveError();
	}

	return Ok(Message{LeaveMessage{.nodeInfo = *maybeInfo, .token = *maybeToken}});
}


Result<Message, Error>
parseBroadcastMessage(ByteReader& reader) noexcept {
	Decoder decoder{reader};

	auto maybeInfo = decoder.readNodeInfo();
	if (!maybeInfo) {
		return maybeInfo.moveError();
	}

	return Ok(Message{BroadcastMessage{.nodeInfo = *maybeInfo}});
}


Result<Message, Error>
parsePingMessage(ByteReader& reader) noexcept {
	Decoder decoder{reader};

	auto maybeOrigin = decoder.readNodeID();
	if (!maybeOrigin) {
		return maybeOrigin.moveError();
	}

	auto maybeTarget = decoder.readNodeID();
	if (!maybeTarget) {
		return maybeTarget.moveError();
	}

	auto maybeTtl = decoder.readUInt8();
	if (!maybeTtl) {
		return maybeTtl.moveError();
	}

	return Ok(Message{PingMessage{.originId = *maybeOrigin, .targetId = *maybeTarget, .ttl = *maybeTtl}});
}


Result<Message, Error>
parsePongMessage(ByteReader& reader) noexcept {
	Decoder decoder{reader};

	auto maybeOrigin = decoder.readNodeID();
	if (!maybeOrigin) {
		return maybeOrigin.moveError();
	}

	auto maybeTarget = decoder.readNodeInfo();
	if (!maybeTarget) {
		return maybeTarget.moveError();
	}

	auto maybeTtl = decoder.readUInt8();
	if (!maybeTtl) {
		return maybeTtl.moveError();
	}

	return Ok(Message{PongMessage{.originId = *maybeOrigin, .targetInfo = *maybeTarget, .ttl = *maybeTtl}});
}

}  // anonymous namespace


Result<Gossip::MessageHeader, Error>
MessageParser::parseMessageHeader(ByteReader& src) const noexcept {
	if (src.remaining() < Gossip::headerSize()) {
		return makeError(TribeError::TruncatedMessage, "MessageParser::parseMessageHeader");
	}

	byte messageBytecode = 0;
	if (auto const res = src.readLE(messageBytecode); !res) {
		return makeError(TribeError::TruncatedMessage, "MessageParser::parseMessageHeader");
	}

	auto const type = static_cast<Gossip::MessageType>(messageBytecode);
	switch (type) {
	case Gossip::MessageType::JoinReq:
	case Gossip::MessageType::JoinAck:
	case Gossip::MessageType::JoinRedirect:
	case Gossip::MessageType::JoinNak:
	case Gossip::MessageType::Leave:
	case Gossip::MessageType::PingDirect:
	case Gossip::MessageType::PongDirect:
	case Gossip::MessageType::Broadcast:
		return Ok(Gossip::MessageHeader{type});
	}

	return makeError(TribeError::InvalidMessage, "MessageParser::parseMessageHeader");
}


Result<Message, Error>
MessageParser::parse(ByteReader& src) const noexcept {
	auto maybeHeader = parseMessageHeader(src);
	if (!maybeHeader) {
		return maybeHeader.moveError();
	}

	switch ((*maybeHeader).type) {
	case Gossip::MessageType::JoinReq:      return parseJoinRequest(src);
	case Gossip::MessageType::JoinAck:      return parseJoinAck(src);
	case Gossip::MessageType::JoinRedirect: return parseJoinRedirect(src);
	case Gossip::MessageType::JoinNak:      return parseConnectRejected(src);
	case Gossip::MessageType::Leave:        return parseLeaveMessage(src);
	case Gossip::MessageType::PingDirect:   return parsePingMessage(src);
	case Gossip::MessageType::PongDirect:   return parsePongMessage(src);
	case Gossip::MessageType::Broadcast:    return parseBroadcastMessage(src);
	}

	return makeError(TribeError::InvalidMessage, "MessageParser::parse");
}
