/*
*  Copyright 2027 Ivan Ryabov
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
 * libtribe: Signed datagrams
 *	@file		src/protocol/seal.cpp
 *	@brief		HMAC-SHA256 signatures of datagrams, with two secrets
 ******************************************************************************/
#include "tribe/protocol/seal.hpp"

#include "tribe/errorDomain.hpp"
#include "tribe/protocol/messageParser.hpp"
#include "tribe/protocol/messageWriter.hpp"

#include <solace/byteReader.hpp>
#include <solace/byteWriter.hpp>
#include <solace/stringView.hpp>
#include <solace/utils.hpp>

#include <algorithm>


using namespace Solace;


namespace tribe {

namespace /* anonymous */ {

/// The secret itself never signs. So if it gets another use one day, nothing made for that one counts as a signature.
hashing::HmacSha256
keyToSign(MemoryView secret) noexcept {
	auto const key = hashing::HmacSha256{secret}.sign(StringView{"libtribe 2 sign"}.view());

	return hashing::HmacSha256{key.data()};
}

/// The time that this takes does not tell how much of a wrong tag was right.
bool
isTagRight(hashing::HmacSha256::Tag const& expected, MemoryView tag) noexcept {
	uint32 difference = 0;
	for (MemoryView::size_type i = 0; i < Seal::TagSize; ++i) {
		difference |= static_cast<uint32>(expected[i] ^ tag[i]);
	}

	return difference == 0;
}

}  // anonymous namespace


Seal::Key const*
Seal::findKey(uint8 number) const noexcept {
	auto const found = std::find_if(_keys.begin(), _keys.end(), [number](Key const& key) noexcept {
		return key.number == number;
	});

	return (found != _keys.end()) ? &*found : nullptr;
}


Result<void, Error>
Seal::addKey(uint8 number, MemoryView secret) noexcept {
	if (number == 0 || secret.empty() || findKey(number)) {
		return makeError(TribeError::InvalidKey, "Seal::addKey");
	}
	if (!_keys.push_back(Key{.number = number, .signature = keyToSign(secret)})) {
		return makeError(TribeError::CapacityExceeded, "Seal::addKey");
	}
	if (_signingKey == 0) {
		_signingKey = number;
	}

	return Ok();
}


Result<void, Error>
Seal::setKeys(Secret const& signing, Optional<Secret> const& accepted) noexcept {
	Seal changed{_clusterId};
	if (auto res = changed.addKey(signing.number, signing.bytes); !res) {
		return res;
	}
	if (accepted) {
		if (auto res = changed.addKey((*accepted).number, (*accepted).bytes); !res) {
			return res;
		}
	}
	_keys       = changed._keys;
	_signingKey = changed._signingKey;

	return Ok();
}


Result<void, Error>
Seal::signWith(uint8 number) noexcept {
	if (!findKey(number)) {
		return makeError(TribeError::UnknownKey, "Seal::signWith");
	}
	_signingKey = number;

	return Ok();
}


Result<void, Error>
Seal::removeKey(uint8 number) noexcept {
	if (!findKey(number)) {
		return makeError(TribeError::UnknownKey, "Seal::removeKey");
	}
	if (number == _signingKey) {
		return makeError(TribeError::InvalidKey, "Seal::removeKey");
	}
	// There are two, and the other one signs.
	if (_keys[0].number == number) {
		_keys[0] = _keys[1];
	}
	_keys.pop_back();

	return Ok();
}


uint64
Seal::nextStamp(uint64 wallTimeUs) noexcept {
	// If the clock was set back, nobody accepts the times that were given before. Going on with them would not help.
	bool const isClockSetBack = _lastStamp > wallTimeUs && _lastStamp - wallTimeUs > _maxClockSkewUs;
	_lastStamp                = isClockSetBack ? wallTimeUs : std::max(_lastStamp + 1U, wallTimeUs);

	return _lastStamp;
}


Result<MemoryView, Error>
Seal::close(Message const& message, uint64 wallTimeUs, MutableMemoryView dest) noexcept {
	auto const* key     = findKey(_signingKey);
	auto const  tagSize = key ? MemoryView::size_type{TagSize} : 0U;
	auto const  room    = std::min<MemoryView::size_type>(dest.size(), Gossip::MaxMessageSize);
	if (room < tagSize) {
		return makeError(TribeError::BufferOverflow, "Seal::close");
	}

	ByteWriter writer{dest.slice(0, room - tagSize)};
	if (auto res = MessageWriter{writer, _clusterId, nextStamp(wallTimeUs), _signingKey}.write(message); !res) {
		return res.moveError();
	}

	auto const size = writer.viewWritten().size();
	if (key) {
		auto const tag = key->signature.sign(writer.viewWritten());
		if (!dest.slice(size, size + tagSize).write(tag.data().slice(0, tagSize))) {
			return makeError(TribeError::BufferOverflow, "Seal::close");
		}
	}

	return Ok(MemoryView{dest.slice(0, size + tagSize)});
}


Result<Opened, Error>
Seal::open(MemoryView datagram, uint64 wallTimeUs) noexcept {
	MessageParser const parser{};
	ByteReader          reader{datagram};

	auto maybeHeader = parser.parseMessageHeader(reader);
	if (!maybeHeader) {
		_counters.undecodable += 1U;
		return maybeHeader.moveError();
	}

	auto const& header = *maybeHeader;
	if (header.clusterId != _clusterId) {
		_counters.undecodable += 1U;
		return makeError(TribeError::ClusterMismatch, "Seal::open");
	}

	if (header.key == 0 && !_keys.empty()) {
		_counters.notSigned += 1U;
		return makeError(TribeError::NotSigned, "Seal::open");
	}

	if (header.key != 0) {
		// Also without any secret: to read a signature that was not checked would look as if it had been.
		auto const* key = findKey(header.key);
		if (!key) {
			_counters.unknownKey += 1U;
			return makeError(TribeError::UnknownKey, "Seal::open");
		}
		if (datagram.size() < Gossip::headerSize() + TagSize) {
			_counters.wrongSignature += 1U;
			return makeError(TribeError::WrongSignature, "Seal::open");
		}

		auto const signedSize = datagram.size() - TagSize;
		if (!isTagRight(key->signature.sign(datagram.slice(0, signedSize)), datagram.slice(signedSize, datagram.size()))) {
			_counters.wrongSignature += 1U;
			return makeError(TribeError::WrongSignature, "Seal::open");
		}
		// The tag is not a part of the message, even if fields are missing there.
		datagram = datagram.slice(0, signedSize);
	}

	ByteReader body{datagram.slice(Gossip::headerSize(), datagram.size())};
	auto       maybeMessage = parser.parseBody(header, body);
	if (!maybeMessage) {
		_counters.undecodable += 1U;
		return maybeMessage.moveError();
	}

	bool const timely = isTimely(header.stamp, wallTimeUs, _maxClockSkewUs);
	if (!timely) {
		_counters.wrongTime += 1U;
	}

	return Ok(Opened{
			.header  = header,
			.message = maybeMessage.moveResult(),
			.trust   = timely ? SenderTrust::ClusterMember : SenderTrust::WrongTime,
	});
}

}  // End of namespace tribe
