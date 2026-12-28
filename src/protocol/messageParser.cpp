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
 *	@brief		Zero-allocation versioned gossip wire decoder implementation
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

	auto maybePeerCount = decoder.readUInt32();
	if (!maybePeerCount) {
		return maybePeerCount.moveError();
	}

	auto maybeCapacity = decoder.readUInt32();
	if (!maybeCapacity) {
		return maybeCapacity.moveError();
	}

	auto maybeSample = decoder.readSampleList();
	if (!maybeSample) {
		return maybeSample.moveError();
	}

	return Ok(Message{ConnectResponseAck{
			.token     = *maybeToken,
			.self      = *maybeSelf,
			.peerCount = *maybePeerCount,
			.capacity  = *maybeCapacity,
			.sample    = maybeSample.moveResult(),
	}});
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
parsePingMessage(ByteReader& reader) noexcept {
	Decoder decoder{reader};

	auto maybeSeq = decoder.readUInt32();
	if (!maybeSeq) {
		return maybeSeq.moveError();
	}

	auto maybeOrigin = decoder.readNodeInfo();
	if (!maybeOrigin) {
		return maybeOrigin.moveError();
	}

	auto maybeTarget = decoder.readNodeID();
	if (!maybeTarget) {
		return maybeTarget.moveError();
	}

	auto maybeGossip = decoder.readGossipList();
	if (!maybeGossip) {
		return maybeGossip.moveError();
	}

	auto maybeSample = decoder.readSampleList();
	if (!maybeSample) {
		return maybeSample.moveError();
	}

	return Ok(Message{PingMessage{
			.seqNo    = *maybeSeq,
			.origin   = *maybeOrigin,
			.targetId = *maybeTarget,
			.gossip   = maybeGossip.moveResult(),
			.sample   = maybeSample.moveResult(),
	}});
}


Result<Message, Error>
parsePingRequestMessage(ByteReader& reader) noexcept {
	Decoder decoder{reader};

	auto maybeSeq = decoder.readUInt32();
	if (!maybeSeq) {
		return maybeSeq.moveError();
	}

	auto maybeOrigin = decoder.readNodeInfo();
	if (!maybeOrigin) {
		return maybeOrigin.moveError();
	}

	auto maybeTargetId = decoder.readNodeID();
	if (!maybeTargetId) {
		return maybeTargetId.moveError();
	}

	auto maybeTargetAddr = decoder.readAddress();
	if (!maybeTargetAddr) {
		return maybeTargetAddr.moveError();
	}

	auto maybeGossip = decoder.readGossipList();
	if (!maybeGossip) {
		return maybeGossip.moveError();
	}

	return Ok(Message{PingRequestMessage{
			.seqNo         = *maybeSeq,
			.origin        = *maybeOrigin,
			.targetId      = *maybeTargetId,
			.targetAddress = *maybeTargetAddr,
			.gossip        = maybeGossip.moveResult(),
	}});
}


Result<Message, Error>
parseAckMessage(ByteReader& reader) noexcept {
	Decoder decoder{reader};

	auto maybeSeq = decoder.readUInt32();
	if (!maybeSeq) {
		return maybeSeq.moveError();
	}

	auto maybeResponder = decoder.readNodeInfo();
	if (!maybeResponder) {
		return maybeResponder.moveError();
	}

	auto maybeGossip = decoder.readGossipList();
	if (!maybeGossip) {
		return maybeGossip.moveError();
	}

	auto maybeSample = decoder.readSampleList();
	if (!maybeSample) {
		return maybeSample.moveError();
	}

	return Ok(Message{AckMessage{
			.seqNo     = *maybeSeq,
			.responder = *maybeResponder,
			.gossip    = maybeGossip.moveResult(),
			.sample    = maybeSample.moveResult(),
	}});
}


Result<Message, Error>
parseNackMessage(ByteReader& reader) noexcept {
	Decoder decoder{reader};

	auto maybeSeq = decoder.readUInt32();
	if (!maybeSeq) {
		return maybeSeq.moveError();
	}

	auto maybeTarget = decoder.readNodeID();
	if (!maybeTarget) {
		return maybeTarget.moveError();
	}

	return Ok(Message{NackMessage{
			.seqNo    = *maybeSeq,
			.targetId = *maybeTarget,
	}});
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
parseDisconnectMessage(ByteReader& reader) noexcept {
	Decoder decoder{reader};

	auto maybeInfo = decoder.readNodeInfo();
	if (!maybeInfo) {
		return maybeInfo.moveError();
	}

	auto maybeAddr = decoder.readAddress();
	if (!maybeAddr) {
		return maybeAddr.moveError();
	}

	return Ok(Message{DisconnectMessage{.nodeInfo = *maybeInfo, .altAddress = *maybeAddr}});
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
parseBody(Gossip::MessageType type, ByteReader& src) noexcept {
	switch (type) {
	case Gossip::MessageType::JoinReq:      return parseJoinRequest(src);
	case Gossip::MessageType::JoinAck:      return parseJoinAck(src);
	case Gossip::MessageType::JoinRedirect: return parseJoinRedirect(src);
	case Gossip::MessageType::JoinNak:      return parseConnectRejected(src);
	case Gossip::MessageType::Ping:         return parsePingMessage(src);
	case Gossip::MessageType::PingReq:      return parsePingRequestMessage(src);
	case Gossip::MessageType::Ack:          return parseAckMessage(src);
	case Gossip::MessageType::Nack:         return parseNackMessage(src);
	case Gossip::MessageType::Leave:        return parseLeaveMessage(src);
	case Gossip::MessageType::Disconnect:   return parseDisconnectMessage(src);
	case Gossip::MessageType::Broadcast:    return parseBroadcastMessage(src);
	}

	return makeError(TribeError::InvalidMessage, "MessageParser::parse");
}

}  // anonymous namespace


Result<Gossip::MessageHeader, Error>
MessageParser::parseMessageHeader(ByteReader& src) const noexcept {
	if (src.remaining() < Gossip::headerSize()) {
		return makeError(TribeError::TruncatedMessage, "MessageParser::parseMessageHeader");
	}

	Decoder decoder{src};

	auto maybeVersion = decoder.readUInt8();
	if (!maybeVersion) {
		return maybeVersion.moveError();
	}
	if (*maybeVersion != Gossip::ProtocolVersion) {
		return makeError(TribeError::UnsupportedVersion, "MessageParser::parseMessageHeader");
	}

	auto maybeBytecode = decoder.readUInt8();
	if (!maybeBytecode) {
		return maybeBytecode.moveError();
	}

	auto maybeClusterId = decoder.readUInt32();
	if (!maybeClusterId) {
		return maybeClusterId.moveError();
	}

	auto const type = static_cast<Gossip::MessageType>(*maybeBytecode);
	switch (type) {
	case Gossip::MessageType::JoinReq:
	case Gossip::MessageType::JoinAck:
	case Gossip::MessageType::JoinRedirect:
	case Gossip::MessageType::JoinNak:
	case Gossip::MessageType::Ping:
	case Gossip::MessageType::PingReq:
	case Gossip::MessageType::Ack:
	case Gossip::MessageType::Nack:
	case Gossip::MessageType::Leave:
	case Gossip::MessageType::Disconnect:
	case Gossip::MessageType::Broadcast:
		return Ok(Gossip::MessageHeader{
				.version   = *maybeVersion,
				.type      = type,
				.clusterId = GroupID{.value = *maybeClusterId},
		});
	}

	return makeError(TribeError::InvalidMessage, "MessageParser::parseMessageHeader");
}


Result<Envelope, Error>
MessageParser::parseEnvelope(ByteReader& src) const noexcept {
	auto maybeHeader = parseMessageHeader(src);
	if (!maybeHeader) {
		return maybeHeader.moveError();
	}

	auto maybeMsg = parseBody((*maybeHeader).type, src);
	if (!maybeMsg) {
		return maybeMsg.moveError();
	}

	return Ok(Envelope{
			.clusterId = (*maybeHeader).clusterId,
			.message   = maybeMsg.moveResult(),
	});
}


Result<Message, Error>
MessageParser::parse(ByteReader& src, GroupID expectedCluster) const noexcept {
	auto maybeEnv = parseEnvelope(src);
	if (!maybeEnv) {
		return maybeEnv.moveError();
	}

	if ((*maybeEnv).clusterId != expectedCluster) {
		return makeError(TribeError::ClusterMismatch, "MessageParser::parse");
	}

	return Ok(mv((*maybeEnv).message));
}
