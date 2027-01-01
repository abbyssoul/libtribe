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

/// Reads the fields of a message one after the other, up to the first that is wrong.
class FieldReader {
public:
	explicit FieldReader(ByteReader& src) noexcept : _decoder{src} {}

	FieldReader& read(uint8& dest) noexcept      { return take(&Decoder::readUInt8, dest); }
	FieldReader& read(uint32& dest) noexcept     { return take(&Decoder::readUInt32, dest); }
	FieldReader& read(uint64& dest) noexcept     { return take(&Decoder::readUInt64, dest); }
	FieldReader& read(NodeID& dest) noexcept     { return take(&Decoder::readNodeID, dest); }
	FieldReader& read(NodeInfo& dest) noexcept   { return take(&Decoder::readNodeInfo, dest); }
	FieldReader& read(Address& dest) noexcept    { return take(&Decoder::readAddress, dest); }
	FieldReader& read(GossipList& dest) noexcept { return take(&Decoder::readGossipList, dest); }
	FieldReader& read(SampleList& dest) noexcept { return take(&Decoder::readSampleList, dest); }
	FieldReader& readOptional(Address& dest) noexcept { return take(&Decoder::readOptionalAddress, dest); }

	FieldReader& read(JoinRefusal& dest) noexcept {
		uint8 value = 0;
		read(value);
		dest = static_cast<JoinRefusal>(value);

		return *this;
	}

	/// @return @p value, or what was wrong with the first bad field.
	template <typename T, typename V>
	Result<T, Error> result(V&& value) noexcept {
		if (!_status) {
			return _status.moveError();
		}

		return Ok(T{fwd<V>(value)});
	}

private:
	template <typename T>
	FieldReader& take(Result<T, Error> (Decoder::*readField)() noexcept, T& dest) noexcept {
		if (_status) {
			if (auto maybeValue = (_decoder.*readField)(); maybeValue) {
				dest = maybeValue.moveResult();
			} else {
				_status = maybeValue.moveError();
			}
		}

		return *this;
	}

	Decoder             _decoder;
	Result<void, Error> _status{Ok()};
};


/// @param header Its sender and receiver belong to the message too.
Result<Message, Error>
parseBody(Gossip::MessageHeader const& header, ByteReader& src) noexcept {
	FieldReader reader{src};

	switch (header.type) {
	case Gossip::MessageType::JoinReq: {
		ConnectRequest message{.nodeInfo = {.id = header.from}, .to = header.to};
		reader.read(message.nodeInfo.gen).read(message.token);
		reader.readOptional(message.address).readOptional(message.toAddress);

		return reader.result<Message>(message);
	}
	case Gossip::MessageType::JoinAck: {
		ConnectResponseAck message{.self = {.id = header.from}, .to = header.to};
		reader.read(message.token).read(message.self.gen).read(message.peerCount).read(message.capacity);
		reader.read(message.sample);

		return reader.result<Message>(message);
	}
	case Gossip::MessageType::JoinRedirect: {
		ConnectResponseRedirect message{.from = header.from, .to = header.to};
		reader.read(message.token).read(message.reason).read(message.altAddress);

		return reader.result<Message>(message);
	}
	case Gossip::MessageType::JoinNak: {
		ConnectResponseRejected message{.from = header.from, .to = header.to};
		reader.read(message.token).read(message.reason).read(message.retryAfterMs);

		return reader.result<Message>(message);
	}
	case Gossip::MessageType::Ping: {
		PingMessage message{.origin = {.id = header.from}, .targetId = header.to};
		reader.read(message.seqNo).read(message.origin.gen).read(message.gossip).read(message.sample);

		return reader.result<Message>(message);
	}
	case Gossip::MessageType::PingReq: {
		PingRequestMessage message{.origin = {.id = header.from}, .to = header.to};
		reader.read(message.seqNo).read(message.origin.gen).read(message.targetId).read(message.targetAddress);
		reader.read(message.gossip);

		return reader.result<Message>(message);
	}
	case Gossip::MessageType::Ack: {
		AckMessage message{.responder = {.id = header.from}, .to = header.to};
		reader.read(message.seqNo).read(message.responder.gen).read(message.gossip).read(message.sample);

		return reader.result<Message>(message);
	}
	case Gossip::MessageType::RelayedAck: {
		RelayedAckMessage message{.from = header.from, .to = header.to};
		reader.read(message.seqNo).read(message.responder).read(message.gossip);

		return reader.result<Message>(message);
	}
	case Gossip::MessageType::Nack: {
		NackMessage message{.from = header.from, .to = header.to};
		reader.read(message.seqNo).read(message.targetId);

		return reader.result<Message>(message);
	}
	case Gossip::MessageType::Leave: {
		LeaveMessage message{.nodeInfo = {.id = header.from}, .to = header.to};
		reader.read(message.nodeInfo.gen);

		return reader.result<Message>(message);
	}
	case Gossip::MessageType::Disconnect: {
		DisconnectMessage message{.nodeInfo = {.id = header.from}, .to = header.to};
		reader.read(message.nodeInfo.gen).read(message.altAddress);

		return reader.result<Message>(message);
	}
	case Gossip::MessageType::Broadcast: {
		BroadcastMessage message{.nodeInfo = {.id = header.from}};
		reader.read(message.nodeInfo.gen);

		return reader.result<Message>(message);
	}
	}

	return makeError(TribeError::InvalidMessage, "MessageParser::parse");
}

}  // anonymous namespace


Result<Gossip::MessageHeader, Error>
MessageParser::parseMessageHeader(ByteReader& src) const noexcept {
	// A short datagram of another version is still one of another version.
	if (src.remaining() > 0 && src.viewRemaining()[0] != Gossip::ProtocolVersion) {
		return makeError(TribeError::UnsupportedVersion, "MessageParser::parseMessageHeader");
	}
	if (src.remaining() < Gossip::headerSize()) {
		return makeError(TribeError::TruncatedMessage, "MessageParser::parseMessageHeader");
	}

	Gossip::MessageHeader header{};
	uint8                 type  = 0;
	uint8                 flags = 0;
	FieldReader           reader{src};
	reader.read(header.version).read(type).read(header.key).read(flags).read(header.clusterId.value);
	reader.read(header.from).read(header.to).read(header.stamp);

	// A later version gives the flags a meaning, which this one would miss.
	if (flags != 0) {
		return makeError(TribeError::InvalidMessage, "MessageParser::parseMessageHeader");
	}
	header.type = static_cast<Gossip::MessageType>(type);

	return reader.result<Gossip::MessageHeader>(header);
}


Result<Envelope, Error>
MessageParser::parseEnvelope(ByteReader& src) const noexcept {
	auto maybeHeader = parseMessageHeader(src);
	if (!maybeHeader) {
		return maybeHeader.moveError();
	}

	auto maybeMsg = parseBody(*maybeHeader, src);
	if (!maybeMsg) {
		return maybeMsg.moveError();
	}

	return Ok(Envelope{.header = *maybeHeader, .message = maybeMsg.moveResult()});
}


Result<Message, Error>
MessageParser::parse(ByteReader& src, GroupID expectedCluster) const noexcept {
	auto maybeEnv = parseEnvelope(src);
	if (!maybeEnv) {
		return maybeEnv.moveError();
	}

	if ((*maybeEnv).header.clusterId != expectedCluster) {
		return makeError(TribeError::ClusterMismatch, "MessageParser::parse");
	}

	return Ok(mv((*maybeEnv).message));
}
