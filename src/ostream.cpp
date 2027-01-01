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
 * libtribe: Stream Formatting
 *	@file		src/ostream.cpp
 *	@brief		Platform-independent stream formatting for Address, NodeInfo and Peer
 ******************************************************************************/
#include "tribe/ostream.hpp"

#include <iomanip>


using namespace Solace;


namespace tribe {

std::ostream&
operator<< (std::ostream& ostr, Address const& address) {
	switch (address.family) {
	case AddressFamily::IPv4: {
		ostr.put('\'');
		ostr << static_cast<uint32>(address.bytes[0]) << '.'
			 << static_cast<uint32>(address.bytes[1]) << '.'
			 << static_cast<uint32>(address.bytes[2]) << '.'
			 << static_cast<uint32>(address.bytes[3]) << ':'
			 << address.port;
		ostr.put('\'');
	} break;
	case AddressFamily::IPv6: {
		auto const flags = ostr.flags();
		ostr << "'[";
		ostr << std::hex;
		for (size_t i = 0; i < 8; ++i) {
			if (i > 0) {
				ostr.put(':');
			}
			auto const group = static_cast<uint16>(
					(static_cast<uint16>(address.bytes[2 * i]) << 8U) | address.bytes[2 * i + 1]);
			ostr << group;
		}
		ostr.flags(flags);
		ostr << "]:" << address.port << '\'';
	} break;
	case AddressFamily::Unspecified:
		ostr << "<Unspecified Address>";
		break;
	}

	return ostr;
}


std::ostream&
operator<< (std::ostream& ostr, NodeID id) {
	auto const flags = ostr.flags();
	ostr << std::hex;
	if (id.high != 0) {
		auto const fill = ostr.fill('0');
		ostr << id.high << std::setw(16) << id.low;
		ostr.fill(fill);
	} else {
		ostr << id.low;
	}
	ostr.flags(flags);

	return ostr;
}


std::ostream&
operator<< (std::ostream& ostr, NodeInfo node) {
	return ostr << "{id: '" << node.id << "', gen: " << node.gen << "}";
}


std::ostream&
operator<< (std::ostream& ostr, JoinRefusal reason) {
	switch (reason) {
	case JoinRefusal::Unauthorized: return ostr << "Unauthorized";
	case JoinRefusal::Overloaded:   return ostr << "Overloaded";
	case JoinRefusal::Forbidden:    return ostr << "Forbidden";
	case JoinRefusal::ClockSkew:    return ostr << "ClockSkew";
	}

	return ostr << static_cast<uint32>(reason);  // One of a later version
}


std::ostream&
operator<< (std::ostream& ostr, Peer const& peer) {
	auto const flags     = ostr.flags();
	auto const precision = ostr.precision();
	ostr << "{ generation: " << peer.generation << ", "
		 << "address: " << peer.address << ", "
		 << "ttl: " << peer.liveness.ttl << ", "
		 << "alive: " << std::fixed << std::setprecision(2) << peer.liveness.probability << "}";
	ostr.flags(flags);
	ostr.precision(precision);

	return ostr;
}

}  // End of namespace tribe
