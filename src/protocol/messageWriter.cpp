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

Result<void, Error>
writeHeader(Encoder& encoder, Gossip::MessageType messageType, GroupID clusterId) noexcept {
	if (auto res = encoder.write(Gossip::ProtocolVersion); !res) {
		return res;
	}
	if (auto res = encoder.write(static_cast<byte>(messageType)); !res) {
		return res;
	}

	return encoder.write(clusterId.value);
}

}  // anonymous namespace


Result<void, Error>
MessageWriter::write(BroadcastMessage const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::Broadcast, _clusterId); !res) {
		return res;
	}

	return encode.write(message.nodeInfo);
}


Result<void, Error>
MessageWriter::write(ConnectRequest const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::JoinReq, _clusterId); !res) {
		return res;
	}
	if (auto res = encode.write(message.nodeInfo); !res) {
		return res;
	}
	if (auto res = encode.write(message.token); !res) {
		return res;
	}

	return encode.write(message.auth);
}


Result<void, Error>
MessageWriter::write(ConnectResponseAck const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::JoinAck, _clusterId); !res) {
		return res;
	}
	if (auto res = encode.write(message.token); !res) {
		return res;
	}
	if (auto res = encode.write(message.self); !res) {
		return res;
	}
	if (auto res = encode.write(message.peerCount); !res) {
		return res;
	}
	if (auto res = encode.write(message.capacity); !res) {
		return res;
	}

	return encode.write(message.sample);
}


Result<void, Error>
MessageWriter::write(ConnectResponseRedirect const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::JoinRedirect, _clusterId); !res) {
		return res;
	}
	if (auto res = encode.write(message.altAddress); !res) {
		return res;
	}

	return encode.write(message.reason);
}


Result<void, Error>
MessageWriter::write(ConnectResponseRejected const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::JoinNak, _clusterId); !res) {
		return res;
	}

	return encode.write(message.reason);
}


Result<void, Error>
MessageWriter::write(PingMessage const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::Ping, _clusterId); !res) {
		return res;
	}
	if (auto res = encode.write(message.seqNo); !res) {
		return res;
	}
	if (auto res = encode.write(message.origin); !res) {
		return res;
	}
	if (auto res = encode.write(message.targetId); !res) {
		return res;
	}
	if (auto res = encode.write(message.gossip); !res) {
		return res;
	}

	return encode.write(message.sample);
}


Result<void, Error>
MessageWriter::write(PingRequestMessage const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::PingReq, _clusterId); !res) {
		return res;
	}
	if (auto res = encode.write(message.seqNo); !res) {
		return res;
	}
	if (auto res = encode.write(message.origin); !res) {
		return res;
	}
	if (auto res = encode.write(message.targetId); !res) {
		return res;
	}
	if (auto res = encode.write(message.targetAddress); !res) {
		return res;
	}

	return encode.write(message.gossip);
}


Result<void, Error>
MessageWriter::write(AckMessage const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::Ack, _clusterId); !res) {
		return res;
	}
	if (auto res = encode.write(message.seqNo); !res) {
		return res;
	}
	if (auto res = encode.write(message.responder); !res) {
		return res;
	}
	if (auto res = encode.write(message.gossip); !res) {
		return res;
	}

	return encode.write(message.sample);
}


Result<void, Error>
MessageWriter::write(NackMessage const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::Nack, _clusterId); !res) {
		return res;
	}
	if (auto res = encode.write(message.seqNo); !res) {
		return res;
	}

	return encode.write(message.targetId);
}


Result<void, Error>
MessageWriter::write(LeaveMessage const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::Leave, _clusterId); !res) {
		return res;
	}
	if (auto res = encode.write(message.nodeInfo); !res) {
		return res;
	}

	return encode.write(message.token);
}


Result<void, Error>
MessageWriter::write(DisconnectMessage const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::Disconnect, _clusterId); !res) {
		return res;
	}
	if (auto res = encode.write(message.nodeInfo); !res) {
		return res;
	}

	return encode.write(message.altAddress);
}


Result<void, Error>
MessageWriter::write(Message const& message) noexcept {
	return std::visit([this](auto const& msg) noexcept { return write(msg); }, message);
}
