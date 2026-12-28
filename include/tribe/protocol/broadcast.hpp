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
 * libtribe: Broadcast Message
 *	@file		tribe/protocol/broadcast.hpp
 *	@brief		UDP broadcast discovery message
 ******************************************************************************/
#pragma once
#ifndef TRIBE_PROTOCOL_BROADCAST_HPP
#define TRIBE_PROTOCOL_BROADCAST_HPP

#include "tribe/nodeInfo.hpp"


namespace tribe {

/// Broadcast message to elicit peer introduction.
struct BroadcastMessage {
	NodeInfo nodeInfo{};

	constexpr bool operator== (BroadcastMessage const&) const noexcept = default;
};

}  // End of namespace tribe
#endif  // TRIBE_PROTOCOL_BROADCAST_HPP
