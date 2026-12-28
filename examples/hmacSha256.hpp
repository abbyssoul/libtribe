/*
*  Copyright 2026 Ivan Ryabov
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
 * libtribe Example: HMAC-SHA256
 *	@file		examples/hmacSha256.hpp
 *	@brief		Tag that proves that a datagram comes from a member of the cluster
 ******************************************************************************/
#pragma once
#ifndef TRIBE_EXAMPLES_HMACSHA256_HPP
#define TRIBE_EXAMPLES_HMACSHA256_HPP

#include <solace/byteBuffer.hpp>
#include <solace/hashing/sha2.hpp>
#include <solace/memoryView.hpp>
#include <solace/types.hpp>

#include <cstddef>  // std::size_t


namespace tribe::example {

constexpr std::size_t HmacTagSize = 32;


/// Compute RFC 2104 HMAC-SHA256 over @p payload using @p key (using libsolace's built-in Sha256).
inline Solace::ByteBuffer<HmacTagSize>
computeHmacSha256(Solace::MemoryView key, Solace::MemoryView payload) {
	constexpr std::size_t BlockSize = 64;
	Solace::byte                  keyBlock[BlockSize]{};

	if (key.size() > BlockSize) {
		Solace::hashing::Sha256 kh;
		kh.update(key);
		auto const digest = kh.digest();
		for (std::size_t i = 0; i < HmacTagSize; ++i) {
			keyBlock[i] = digest.view()[i];
		}
	} else {
		for (std::size_t i = 0; i < key.size(); ++i) {
			keyBlock[i] = key[i];
		}
	}

	Solace::byte ipad[BlockSize]{};
	Solace::byte opad[BlockSize]{};
	for (std::size_t i = 0; i < BlockSize; ++i) {
		ipad[i] = static_cast<Solace::byte>(keyBlock[i] ^ 0x36U);
		opad[i] = static_cast<Solace::byte>(keyBlock[i] ^ 0x5CU);
	}

	Solace::hashing::Sha256 inner;
	inner.update(Solace::wrapMemory(ipad, BlockSize));
	inner.update(payload);
	auto const innerDigest = inner.digest();

	Solace::hashing::Sha256 outer;
	outer.update(Solace::wrapMemory(opad, BlockSize));
	outer.update(innerDigest.view());
	auto const outerDigest = outer.digest();

	return Solace::ByteBuffer<HmacTagSize>{outerDigest.view()};
}


inline bool
constantTimeEquals(Solace::MemoryView lhs, Solace::MemoryView rhs) noexcept {
	if (lhs.size() != rhs.size()) {
		return false;
	}
	Solace::byte diff = 0;
	for (Solace::MemoryView::size_type i = 0; i < lhs.size(); ++i) {
		diff |= static_cast<Solace::byte>(lhs[i] ^ rhs[i]);
	}

	return diff == 0;
}

}  // End of namespace tribe::example
#endif  // TRIBE_EXAMPLES_HMACSHA256_HPP
