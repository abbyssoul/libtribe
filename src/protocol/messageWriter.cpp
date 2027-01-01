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
 *	@file		src/protocol/messageWriter.cpp
 *	@brief		Zero-allocation versioned gossip wire encoder implementation
 ******************************************************************************/
#include "tribe/protocol/messageWriter.hpp"

#include "encoder.hpp"


using namespace Solace;
using namespace tribe;


namespace /* anonymous */ {

/// Write one field after the other, up to the first that does not fit.
template <typename... Fields>
Result<void, Error>
writeFields(Encoder& encoder, Fields const&... fields) noexcept {
	Result<void, Error> result = Ok();
	static_cast<void>(((result = encoder.write(fields)).isOk() && ...));

	return result;
}

}  // anonymous namespace


Result<void, Error>
MessageWriter::writeHeader(Gossip::MessageType type, NodeID from, NodeID to) noexcept {
	constexpr uint8 NotSigned = 0;
	constexpr uint8 NoFlags   = 0;

	Encoder encode{_writer};

	return writeFields(encode, Gossip::ProtocolVersion, static_cast<uint8>(type), NotSigned, NoFlags, _clusterId.value,
					   from, to, _stamp);
}


Result<void, Error>
MessageWriter::write(BroadcastMessage const& message) noexcept {
	Encoder encode{_writer};
	if (auto res = writeHeader(Gossip::MessageType::Broadcast, message.nodeInfo.id, NodeID{}); !res) {
		return res;
	}

	return encode.write(message.nodeInfo.gen);
}


Result<void, Error>
MessageWriter::write(ConnectRequest const& message) noexcept {
	Encoder encode{_writer};
	if (auto res = writeHeader(Gossip::MessageType::JoinReq, message.nodeInfo.id, message.to); !res) {
		return res;
	}
	if (auto res = writeFields(encode, message.nodeInfo.gen, message.token); !res) {
		return res;
	}
	if (auto res = encode.writeOptional(message.address); !res) {
		return res;
	}

	return encode.writeOptional(message.toAddress);
}


Result<void, Error>
MessageWriter::write(ConnectResponseAck const& message) noexcept {
	Encoder encode{_writer};
	if (auto res = writeHeader(Gossip::MessageType::JoinAck, message.self.id, message.to); !res) {
		return res;
	}

	return writeFields(encode, message.token, message.self.gen, message.peerCount, message.capacity, message.sample);
}


Result<void, Error>
MessageWriter::write(ConnectResponseRedirect const& message) noexcept {
	Encoder encode{_writer};
	if (auto res = writeHeader(Gossip::MessageType::JoinRedirect, message.from, message.to); !res) {
		return res;
	}

	return writeFields(encode, message.token, static_cast<uint8>(message.reason), message.altAddress);
}


Result<void, Error>
MessageWriter::write(ConnectResponseRejected const& message) noexcept {
	Encoder encode{_writer};
	if (auto res = writeHeader(Gossip::MessageType::JoinNak, message.from, message.to); !res) {
		return res;
	}

	return writeFields(encode, message.token, static_cast<uint8>(message.reason), message.retryAfterMs);
}


Result<void, Error>
MessageWriter::write(PingMessage const& message) noexcept {
	Encoder encode{_writer};
	if (auto res = writeHeader(Gossip::MessageType::Ping, message.origin.id, message.targetId); !res) {
		return res;
	}

	return writeFields(encode, message.seqNo, message.origin.gen, message.gossip, message.sample);
}


Result<void, Error>
MessageWriter::write(PingRequestMessage const& message) noexcept {
	Encoder encode{_writer};
	if (auto res = writeHeader(Gossip::MessageType::PingReq, message.origin.id, message.to); !res) {
		return res;
	}

	return writeFields(encode, message.seqNo, message.origin.gen, message.targetId, message.targetAddress, message.gossip);
}


Result<void, Error>
MessageWriter::write(AckMessage const& message) noexcept {
	Encoder encode{_writer};
	if (auto res = writeHeader(Gossip::MessageType::Ack, message.responder.id, message.to); !res) {
		return res;
	}

	return writeFields(encode, message.seqNo, message.responder.gen, message.gossip, message.sample);
}


Result<void, Error>
MessageWriter::write(RelayedAckMessage const& message) noexcept {
	Encoder encode{_writer};
	if (auto res = writeHeader(Gossip::MessageType::RelayedAck, message.from, message.to); !res) {
		return res;
	}

	return writeFields(encode, message.seqNo, message.responder, message.gossip);
}


Result<void, Error>
MessageWriter::write(NackMessage const& message) noexcept {
	Encoder encode{_writer};
	if (auto res = writeHeader(Gossip::MessageType::Nack, message.from, message.to); !res) {
		return res;
	}

	return writeFields(encode, message.seqNo, message.targetId);
}


Result<void, Error>
MessageWriter::write(LeaveMessage const& message) noexcept {
	Encoder encode{_writer};
	if (auto res = writeHeader(Gossip::MessageType::Leave, message.nodeInfo.id, message.to); !res) {
		return res;
	}

	return encode.write(message.nodeInfo.gen);
}


Result<void, Error>
MessageWriter::write(DisconnectMessage const& message) noexcept {
	Encoder encode{_writer};
	if (auto res = writeHeader(Gossip::MessageType::Disconnect, message.nodeInfo.id, message.to); !res) {
		return res;
	}

	return writeFields(encode, message.nodeInfo.gen, message.altAddress);
}


Result<void, Error>
MessageWriter::write(Message const& message) noexcept {
	return std::visit([this](auto const& msg) noexcept { return write(msg); }, message);
}
