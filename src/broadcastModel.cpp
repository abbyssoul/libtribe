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
 * libtribe: UDP Broadcast Group Model
 *	@file		src/broadcastModel.cpp
 *	@brief		Fixed-capacity UDP discovery broadcast group operations
 ******************************************************************************/
#include "tribe/broadcastModel.hpp"

#include <solace/utils.hpp>


using namespace Solace;


namespace tribe {

Optional<BroadcastGroup>
BroadcastModel::findGroup(Address const& address) const noexcept {
	for (auto const& entry : _groups) {
		if (entry.address == address) {
			return entry.group;
		}
	}

	return none;
}


Optional<BroadcastGroup&>
BroadcastModel::findGroup(Address const& address) noexcept {
	for (auto& entry : _groups) {
		if (entry.address == address) {
			return entry.group;
		}
	}

	return none;
}


Result<void, Error>
BroadcastModel::joinGroup(Address const& address) noexcept {
	if (address.empty()) {
		return makeError(TribeError::InvalidAddress, "BroadcastModel::joinGroup");
	}

	if (findGroup(address).isSome()) {
		return Ok();
	}

	if (_groups.full()) {
		return makeError(TribeError::CapacityExceeded, "BroadcastModel::joinGroup");
	}

	auto res = _groups.emplace_back(BroadcastGroupEntry{.address = address, .group = BroadcastGroup{}});
	if (!res) {
		return makeError(TribeError::CapacityExceeded, "BroadcastModel::joinGroup");
	}

	return Ok();
}


void
BroadcastModel::leaveGroup(Address const& address) noexcept {
	auto const count = _groups.size();
	for (Vector<BroadcastGroupEntry>::size_type i = 0; i < count; ++i) {
		if (_groups[i].address == address) {
			auto const lastIndex = count - 1;
			if (i != lastIndex) {
				using std::swap;
				swap(_groups.view()[i], _groups.view()[lastIndex]);
			}
			_groups.pop_back();

			return;
		}
	}
}


void
BroadcastModel::consumeRounds(Address const& address, uint32 rounds) noexcept {
	auto maybeGroup = findGroup(address);
	if (!maybeGroup) {
		return;
	}

	auto& group = *maybeGroup;
	if (group.ttl <= 0) {
		group.ttl = 0;

		return;
	}

	auto const remaining = static_cast<uint32>(group.ttl);
	group.ttl            = (rounds >= remaining) ? 0 : static_cast<int32>(remaining - rounds);
}


void
BroadcastModel::setRounds(Address const& address, int32 rounds) noexcept {
	auto maybeGroup = findGroup(address);
	if (maybeGroup) {
		(*maybeGroup).ttl = (rounds > 0) ? rounds : 0;
	}
}


Result<BroadcastModel, Error>
makeBroadcastModel(MemoryManager& memManager, uint32 maxGroups) noexcept {
	auto maybeGroups = makeVector<BroadcastGroupEntry>(memManager, maxGroups);
	if (!maybeGroups) {
		return maybeGroups.moveError();
	}

	return Ok(BroadcastModel{maybeGroups.moveResult()});
}


Result<BroadcastModel, Error>
makeBroadcastModel(uint32 maxGroups) noexcept {
	return makeBroadcastModel(getSystemHeapMemoryManager(), maxGroups);
}


Result<void, Error>
update(BroadcastModel& state, BroadcastAction const& action) noexcept {
	struct ActionVisitor {
		BroadcastModel& model;

		Result<void, Error> operator() (JoinBroadcastGroup const& a) const noexcept {
			return model.joinGroup(a.groupAddress);
		}
		Result<void, Error> operator() (LeaveBroadcastGroup const& a) const noexcept {
			model.leaveGroup(a.groupAddress);

			return Ok();
		}
		Result<void, Error> operator() (Broadcast const& a) const noexcept {
			model.consumeRounds(a.groupAddress, a.rounds);

			return Ok();
		}
		Result<void, Error> operator() (UpdateBroadcastRounds const& a) const noexcept {
			model.setRounds(a.groupAddress, a.rounds);

			return Ok();
		}
	};

	return std::visit(ActionVisitor{state}, action);
}

}  // End of namespace tribe
