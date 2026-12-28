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
 *	@brief		Zero-allocation gossip wire encoder implementation
 ******************************************************************************/
#include "tribe/protocol/messageWriter.hpp"

#include "encoder.hpp"


using namespace Solace;
using namespace tribe;


namespace /* anonymous */ {

Result<void, Error>
writeHeader(Encoder& encoder, Gossip::MessageType messageType) noexcept {
	return encoder.write(static_cast<byte>(messageType));
}

}  // anonymous namespace


Result<void, Error>
MessageWriter::write(BroadcastMessage const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::Broadcast); !res) {
		return res;
	}

	return encode.write(message.nodeInfo);
}


Result<void, Error>
MessageWriter::write(ConnectRequest const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::JoinReq); !res) {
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

	if (auto res = writeHeader(encode, Gossip::MessageType::JoinAck); !res) {
		return res;
	}
	if (auto res = encode.write(message.token); !res) {
		return res;
	}

	return encode.write(message.self);
}


Result<void, Error>
MessageWriter::write(ConnectResponseRedirect const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::JoinRedirect); !res) {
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

	if (auto res = writeHeader(encode, Gossip::MessageType::JoinNak); !res) {
		return res;
	}

	return encode.write(message.reason);
}


Result<void, Error>
MessageWriter::write(LeaveMessage const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::Leave); !res) {
		return res;
	}
	if (auto res = encode.write(message.nodeInfo); !res) {
		return res;
	}

	return encode.write(message.token);
}


Result<void, Error>
MessageWriter::write(PingMessage const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::PingDirect); !res) {
		return res;
	}
	if (auto res = encode.write(message.originId); !res) {
		return res;
	}
	if (auto res = encode.write(message.targetId); !res) {
		return res;
	}

	return encode.write(message.ttl);
}


Result<void, Error>
MessageWriter::write(PongMessage const& message) noexcept {
	Encoder encode{_writer};

	if (auto res = writeHeader(encode, Gossip::MessageType::PongDirect); !res) {
		return res;
	}
	if (auto res = encode.write(message.originId); !res) {
		return res;
	}
	if (auto res = encode.write(message.targetInfo); !res) {
		return res;
	}

	return encode.write(message.ttl);
}


Result<void, Error>
MessageWriter::write(Message const& message) noexcept {
	return std::visit([this](auto const& msg) noexcept { return write(msg); }, message);
}
