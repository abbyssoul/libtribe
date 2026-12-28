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
 * libtribe Fuzz Target: Network Address Parser
 *	@file		fuzz/fuzz_address.cpp
 *	@brief		Fuzz tribe::tryParseAddress on arbitrary untrusted text
 ******************************************************************************/
#include "fuzz_common.hpp"

#include "tribe/networkAddress.hpp"
#include "tribe/ostream.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <sstream>


using namespace tribe;
using namespace tribe::fuzz;


extern "C" int
LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size) {
	constexpr std::size_t MaxAddressText = 256;
	if (size > MaxAddressText) {
		return 0;
	}

	auto const maybeAddr = tryParseAddress(asString(data, size));
	if (!maybeAddr) {
		return 0;
	}

	auto const& addr = *maybeAddr;
	check(!addr.empty());
	check(addr.isIPv4() != addr.isIPv6());

	// Formatting a parsed address via operator<< wraps it in single quotes and must round-trip.
	std::ostringstream oss;
	oss << addr;
	auto const formatted = oss.str();
	check(formatted.size() >= 2U && formatted.front() == '\'' && formatted.back() == '\'');
	auto const inner    = Solace::StringView{formatted.data() + 1, formatted.size() - 2U};
	auto const reparsed = tryParseAddress(inner);
	check(reparsed.isOk());
	check(*reparsed == addr);
	check(std::hash<Address>{}(*reparsed) == std::hash<Address>{}(addr));

	return 0;
}
