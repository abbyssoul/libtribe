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
 *	@file		tribe/slotIndex.hpp
 *	@brief		Fixed-capacity hash index that finds the slot of an entry in a table
 ******************************************************************************/
#pragma once
#ifndef TRIBE_SLOTINDEX_HPP
#define TRIBE_SLOTINDEX_HPP

#include <solace/error.hpp>
#include <solace/memoryManager.hpp>
#include <solace/result.hpp>
#include <solace/types.hpp>
#include <solace/vector.hpp>

#include <bit>  // std::bit_ceil


namespace tribe {

/**
 * Finds the slots of table entries by the hash of a key, without a walk through the table.
 *
 * The index knows neither entries nor keys: whoever owns the table tells it of each entry that comes, goes or moves.
 * Several entries may have the same hash. All storage is allocated once through makeSlotIndex().
 */
class SlotIndex {
public:
	/// One place of the hash table.
	struct Cell {
		static constexpr Solace::uint32 Free = 0xFFFFFFFFU;

		Solace::uint32 hash{0};
		Solace::uint32 slot{Free};
	};

	using size_type = Solace::Vector<Cell>::size_type;

	constexpr SlotIndex() noexcept = default;

	/// Adopt a vector filled with free cells, whose size is a power of two. Prefer makeSlotIndex().
	explicit SlotIndex(Solace::Vector<Cell>&& cells) noexcept
		: _cells{Solace::mv(cells)}
	{}

	SlotIndex& swap(SlotIndex& rhs) noexcept {
		using std::swap;
		swap(_cells, rhs._cells);

		return *this;
	}

	/// Call @p visit with each slot whose key has this hash, until it returns true.
	/// @return True if a call of @p visit returned true.
	template <typename F>
	bool visit(Solace::uint32 hash, F&& visit) const noexcept {
		if (_cells.empty()) {
			return false;
		}

		auto const cells = _cells.view();
		// At least half of the cells are free, so each search ends.
		for (auto at = homeOf(hash); cells[at].slot != Cell::Free; at = after(at)) {
			if (cells[at].hash == hash && visit(cells[at].slot)) {
				return true;
			}
		}

		return false;
	}

	/// Number of cells for up to @p capacity entries. Twice as many as entries, or more, keep searches short.
	[[nodiscard]] static constexpr size_type cellsFor(Solace::uint32 capacity) noexcept {
		return std::bit_ceil((capacity > 0U) ? size_type{capacity} * 2U : size_type{2});
	}

	/// Add an entry that is not in the index. There may not be more entries than the capacity given to makeSlotIndex().
	void insert(Solace::uint32 hash, Solace::uint32 slot) noexcept;

	/// Remove an entry, if it is there.
	void remove(Solace::uint32 hash, Solace::uint32 slot) noexcept;

	/// The entry in slot @p from is now in slot @p to.
	void move(Solace::uint32 hash, Solace::uint32 from, Solace::uint32 to) noexcept;

private:
	[[nodiscard]] size_type homeOf(Solace::uint32 hash) const noexcept { return hash & (_cells.size() - 1); }
	[[nodiscard]] size_type after(size_type at) const noexcept { return (at + 1) & (_cells.size() - 1); }

	Solace::Vector<Cell> _cells;
};


inline void
swap(SlotIndex& lhs, SlotIndex& rhs) noexcept {
	lhs.swap(rhs);
}


/// Allocate an index for up to @p capacity entries.
[[nodiscard]]
Solace::Result<SlotIndex, Solace::Error>
makeSlotIndex(Solace::MemoryManager& memManager, Solace::uint32 capacity) noexcept;

}  // End of namespace tribe
#endif  // TRIBE_SLOTINDEX_HPP
