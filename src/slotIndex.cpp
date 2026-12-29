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
 * libtribe: Index of Table Slots
 *	@file		src/slotIndex.cpp
 *	@brief		Open addressing with linear probing, and without markers for removed entries
 ******************************************************************************/
#include "tribe/slotIndex.hpp"

#include <solace/utils.hpp>


using namespace Solace;


namespace tribe {

void
SlotIndex::insert(uint32 hash, uint32 slot) noexcept {
	auto cells = _cells.view();
	auto at    = homeOf(hash);
	while (cells[at].slot != Cell::Free) {
		at = after(at);
	}
	cells[at] = Cell{.hash = hash, .slot = slot};
}


void
SlotIndex::remove(uint32 hash, uint32 slot) noexcept {
	if (_cells.empty()) {
		return;
	}

	auto cells = _cells.view();
	auto hole  = homeOf(hash);
	while (cells[hole].slot != slot) {
		if (cells[hole].slot == Cell::Free) {
			return;
		}
		hole = after(hole);
	}

	// A search ends at a free cell. So entries behind the hole move up, unless that puts them before their home.
	auto const mask = _cells.size() - 1;
	for (auto at = after(hole); cells[at].slot != Cell::Free; at = after(at)) {
		auto const wayFromHome = (at - homeOf(cells[at].hash)) & mask;
		auto const wayFromHole = (at - hole) & mask;
		if (wayFromHome >= wayFromHole) {
			cells[hole] = cells[at];
			hole        = at;
		}
	}
	cells[hole] = Cell{};
}


void
SlotIndex::move(uint32 hash, uint32 from, uint32 to) noexcept {
	if (_cells.empty()) {
		return;
	}

	auto cells = _cells.view();
	for (auto at = homeOf(hash); cells[at].slot != Cell::Free; at = after(at)) {
		if (cells[at].slot == from) {
			cells[at].slot = to;

			return;
		}
	}
}


Result<SlotIndex, Error>
makeSlotIndex(MemoryManager& memManager, uint32 capacity) noexcept {
	auto maybeCells = makeVector<SlotIndex::Cell>(memManager, SlotIndex::cellsFor(capacity));
	if (!maybeCells) {
		return maybeCells.moveError();
	}

	auto cells = maybeCells.moveResult();
	while (!cells.full()) {
		if (auto res = cells.emplace_back(SlotIndex::Cell{}); !res) {
			return res.moveError();
		}
	}

	return Ok(SlotIndex{mv(cells)});
}

}  // End of namespace tribe
