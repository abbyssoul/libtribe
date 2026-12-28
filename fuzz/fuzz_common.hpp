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
 * libtribe Fuzz Targets
 *	@file		fuzz/fuzz_common.hpp
 *	@brief		Shared assertion and input helpers for libFuzzer targets
 ******************************************************************************/
#pragma once
#ifndef TRIBE_FUZZ_COMMON_HPP
#define TRIBE_FUZZ_COMMON_HPP

#include <solace/memoryView.hpp>
#include <solace/stringView.hpp>

#include <cstddef>
#include <cstdint>


namespace tribe::fuzz {

/// Stop with a crash report if a protocol or safety invariant is violated.
inline void
check(bool condition) noexcept {
	if (!condition) {
		__builtin_trap();
	}
}

inline Solace::MemoryView
asBytes(std::uint8_t const* data, std::size_t size) noexcept {
	return Solace::wrapMemory(data, static_cast<Solace::MemoryView::size_type>(size));
}

inline Solace::StringView
asString(std::uint8_t const* data, std::size_t size) noexcept {
	return Solace::StringView{
			reinterpret_cast<char const*>(data),
			static_cast<Solace::StringView::size_type>(size),
	};
}

}  // namespace tribe::fuzz

#endif  // TRIBE_FUZZ_COMMON_HPP
