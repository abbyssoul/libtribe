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
 * libtribe: Node Identity
 *	@file		tribe/nodeInfo.hpp
 *	@brief		Cluster participant identity and generation counters
 ******************************************************************************/
#pragma once
#ifndef TRIBE_NODEINFO_HPP
#define TRIBE_NODEINFO_HPP

#include <solace/error.hpp>
#include <solace/result.hpp>
#include <solace/stringView.hpp>
#include <solace/types.hpp>

#include <cstddef>     // std::size_t
#include <functional>  // std::hash


namespace tribe {

/**
 * Unique identifier of a node within a cluster / group: 128 bits, chosen at random by the node itself.
 * 0 stands for "not known" or "anybody", and is not the id of a node.
 * @note The identifier need not be unique across separate clusters.
 */
struct NodeID {
	Solace::uint64 low{};
	Solace::uint64 high{};

	constexpr bool operator== (NodeID const&) const noexcept = default;
};

/// Identifier of a membership group.
struct GroupID {
	Solace::uint32 value{};

	constexpr bool operator== (GroupID const&) const noexcept = default;
};

/**
 * Identity and incarnation generation of any cluster participant, including self.
 */
struct NodeInfo {
	NodeID		   id{};   ///< Node identifier within the cluster.
	/// Generation / incarnation. It begins with the time when the node started, in milliseconds since 1970, and only the
	/// node itself raises it. One that lies in the future can not be true, see TribeEngine::setClock().
	Solace::uint64 gen{};

	constexpr bool operator== (NodeInfo const&) const noexcept = default;
};

/// Read an id of 1 to 32 hexadecimal digits, as it is written to a std::ostream. 0 is not an id.
[[nodiscard]]
Solace::Result<NodeID, Solace::Error> tryParseNodeID(Solace::StringView value) noexcept;

/// Return a copy of @p info with generation incremented by one.
[[nodiscard]]
constexpr NodeInfo
nextGeneration(NodeInfo info) noexcept {
	return {info.id, info.gen + 1U};
}

/// Return a copy of @p info with generation decremented by one, saturating at zero.
[[nodiscard]]
constexpr NodeInfo
prevGeneration(NodeInfo info) noexcept {
	return {info.id, (info.gen > 0U) ? (info.gen - 1U) : 0U};
}

}  // End of namespace tribe


namespace std {

template <>
struct hash<tribe::NodeID> {
	size_t operator() (tribe::NodeID const& value) const noexcept {
		return std::hash<Solace::uint64>{}(value.low ^ value.high);
	}
};

}  // End of namespace std
#endif  // TRIBE_NODEINFO_HPP
