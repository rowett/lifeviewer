// LifeViewer WebAssembly functions
// Faster versions of LifeViewer functions implemented using WebAssembly SIMD Intrinstics
// See: https://emscripten.org/docs/porting/simd.html#webassembly-simd-intrinsics
//
// Identify
//	updateOccupancyStrict
//	updateCellCounts
//	updateCellCountsSuperOrRuleLoader
//	getHashTwoState
// 	getHashRuleLoaderOrPCAOrExtended
//	getHashGenerations
//	getHashLifeHistory
//	getHashSuper

/*
This file is part of LifeViewer
 Copyright (C) 2015-2026 Chris Rowett

 LifeViewer is free software: you can redistribute it and/or modify
 it under the terms of the GNU General Public License as published by
 the Free Software Foundation, either version 3 of the License, or
 (at your option) any later version.

 This program is distributed in the hope that it will be useful,
 but WITHOUT ANY WARRANTY; without even the implied warranty of
 MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 GNU General Public License for more details.

 You should have received a copy of the GNU General Public License
 along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdint.h>
#include <string.h>
#include <wasm_simd128.h>
#include <emscripten.h>

// reverse byte order
// alive cells in a middle chunk from which the counts are updated with vectors
#define COUNT_VECTOR_MIN 4

#define REVERSE_VEC wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0)

// alive cells in a 16 cell chunk as a 16 bit mask
// (FIRST: bit 15 is the first cell, LAST: bit 0 is the first cell)
// ALIVE_GE: alive if the state is at least aliveStart, ALIVE_ODD: alive if the state is odd (Super and RuleTree)
#define ALIVE_GE(p, aliveVec) wasm_u8x16_ge(wasm_v128_load(p), aliveVec)
#define ALIVE_ODD(p, oneVec) wasm_i8x16_eq(wasm_v128_and(wasm_v128_load(p), oneVec), oneVec)

// write a row of occupancy frame words for the cells left to right from 16 bit chunk masks (bit 15 is the first cell)
// each frame word holds 16 cells, the first in bit 15, and the last word holds the remaining cells in its top bits
#define OCCUPANCY_ROWS(ALIVE, aliveVec) { \
	const uint32_t first = left & ~15; \
	const uint32_t chunks = ((right & ~15) - first) / 16 + 1; \
	const uint32_t shift = left & 15; \
	const uint32_t cells = right - left + 1; \
	const uint32_t words = (cells + 15) >> 4; \
	const uint32_t tail = cells & 15; \
	const uint32_t lastWordMask = tail ? (0xffff << (16 - tail)) & 0xffff : 0xffff; \
	uint32_t rowOffset = generation * bitFrameInBytes; \
	for (uint32_t y = bottom; y <= top; y++) { \
		uint16_t *frameRow = frames + rowOffset; \
		const uint8_t *colourRow = colourGrid + y * colourGridWidth + first; \
		uint32_t prev = wasm_i8x16_bitmask(wasm_i8x16_swizzle(ALIVE(colourRow, aliveVec), REVERSE_VEC)); \
		uint32_t k = 0; \
		if (shift) { \
			/* each word is the end of one chunk and the start of the next */ \
			for (; k + 1 < words; k++) { \
				colourRow += 16; \
				const uint32_t cur = wasm_i8x16_bitmask(wasm_i8x16_swizzle(ALIVE(colourRow, aliveVec), REVERSE_VEC)); \
				frameRow[k] = (prev << shift) | (cur >> (16 - shift)); \
				prev = cur; \
			} \
			uint32_t cur = 0; \
			if (words < chunks) { \
				cur = wasm_i8x16_bitmask(wasm_i8x16_swizzle(ALIVE(colourRow + 16, aliveVec), REVERSE_VEC)); \
			} \
			frameRow[k] = ((prev << shift) | (cur >> (16 - shift))) & lastWordMask; \
		} else { \
			/* each word is a chunk */ \
			for (; k + 1 < words; k++) { \
				frameRow[k] = prev; \
				colourRow += 16; \
				prev = wasm_i8x16_bitmask(wasm_i8x16_swizzle(ALIVE(colourRow, aliveVec), REVERSE_VEC)); \
			} \
			frameRow[k] = prev & lastWordMask; \
		} \
		rowOffset += bitRowInBytes; \
	} \
}

// add one to the count of each alive cell left to right in each row (counts are consecutive, one per cell)
// the first and last chunks of a row are masked to the box; a middle chunk with many alive cells is done with vectors
#define COUNT_CHUNK(mask, chunkCounts) { \
	uint32_t m = (mask); \
	while (m) { \
		(chunkCounts)[__builtin_ctz(m)] += 1; \
		m &= m - 1; \
	} \
}
#define COUNT_ROWS(ALIVE, aliveVec) { \
	const uint32_t first = left & ~15; \
	const uint32_t last = right & ~15; \
	const uint32_t cells = right - left + 1; \
	const uint32_t firstMask = (0xffff << (left & 15)) & 0xffff; \
	const uint32_t lastMask = 0xffff >> (15 - (right & 15)); \
	uint32_t *rowCounts = counts - (left - first); \
	for (uint32_t y = bottom; y <= top; y++) { \
		const uint8_t *colourRow = colourGrid + y * colourGridWidth + first; \
		if (first == last) { \
			COUNT_CHUNK(wasm_i8x16_bitmask(ALIVE(colourRow, aliveVec)) & firstMask & lastMask, rowCounts); \
		} else { \
			COUNT_CHUNK(wasm_i8x16_bitmask(ALIVE(colourRow, aliveVec)) & firstMask, rowCounts); \
			uint32_t *chunkCounts = rowCounts + 16; \
			colourRow += 16; \
			for (uint32_t x = first + 16; x < last; x += 16) { \
				const v128_t aliveCells = ALIVE(colourRow, aliveVec); \
				const uint32_t mask = wasm_i8x16_bitmask(aliveCells); \
				if (__builtin_popcount(mask) >= COUNT_VECTOR_MIN) { \
					/* subtract the all ones lanes (each -1) widened to 32 bits */ \
					const v128_t lo16 = wasm_i16x8_extend_low_i8x16(aliveCells); \
					const v128_t hi16 = wasm_i16x8_extend_high_i8x16(aliveCells); \
					wasm_v128_store(chunkCounts, wasm_i32x4_sub(wasm_v128_load(chunkCounts), wasm_i32x4_extend_low_i16x8(lo16))); \
					wasm_v128_store(chunkCounts + 4, wasm_i32x4_sub(wasm_v128_load(chunkCounts + 4), wasm_i32x4_extend_high_i16x8(lo16))); \
					wasm_v128_store(chunkCounts + 8, wasm_i32x4_sub(wasm_v128_load(chunkCounts + 8), wasm_i32x4_extend_low_i16x8(hi16))); \
					wasm_v128_store(chunkCounts + 12, wasm_i32x4_sub(wasm_v128_load(chunkCounts + 12), wasm_i32x4_extend_high_i16x8(hi16))); \
				} else { \
					COUNT_CHUNK(mask, chunkCounts); \
				} \
				chunkCounts += 16; \
				colourRow += 16; \
			} \
			COUNT_CHUNK(wasm_i8x16_bitmask(ALIVE(colourRow, aliveVec)) & lastMask, chunkCounts); \
		} \
		rowCounts += cells; \
	} \
}

// update cell occupancy for rotor and stator calculation (any frame word size)
static void updateOccupancyStrictAnyFrame(
	uint8_t *const colourGrid,
	uint16_t *const frames,
	const uint32_t bottom,
	const uint32_t left,
	const uint32_t top,
	const uint32_t right,
	const int32_t generation,
	const int32_t bitRowInBytes,
	const int32_t bitFrameInBytes,
	int32_t bitStart,
	const int32_t aliveStart,
	const int32_t colourGridWidth
) {
	// alive cells
	const v128_t alive = wasm_u8x16_splat(aliveStart);

	// reverse byte order
	const v128_t reverse = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// get the frame for this generation
	uint32_t rowOffset = generation * bitFrameInBytes;

	// align row to 16 bytes
	const uint32_t align16Left = (left + 15) & ~15;
	const uint32_t align16Right = right & ~15;

	// compute the first target (either the start of a 16 byte run or if smaller the right)
	const uint32_t leftTarget = align16Left > right + 1 ? right + 1 : align16Left;

	const uint32_t leftDelta = leftTarget - left;

	for (uint32_t y = bottom; y <= top; y++) {
		// find the start of the row for this generation frame
		uint16_t *frameRow = frames + rowOffset;

		// process the left section
		uint32_t frameBits = 0;
		uint32_t x = left;
		int32_t bit = bitStart;

		// read the first cells on the row up to 16 byte alignment or right edge (whichever comes first)
		uint8_t *colourRow = colourGrid + y * colourGridWidth + x;

		while (x < leftTarget) {
			if (*colourRow >= aliveStart) {
				frameBits |= bit;
			}
			bit >>= 1;
			colourRow++;
			x++;
		}

		// do the rest of the row in 16 cell chunks
		while (x < align16Right) {
			// get the next 16 cells
			v128_t row = wasm_v128_load(colourRow);
			row = wasm_u8x16_ge(row, alive);
			row = wasm_i8x16_swizzle(row, reverse);
			const uint32_t mask = wasm_i8x16_bitmask(row);

			// merge the frame mask with the last one
			const uint32_t writeMask = frameBits | (mask >> leftDelta);
			*frameRow = writeMask;
			frameRow++;

			frameBits = mask << (16 - leftDelta);
			x += 16;
			colourRow += 16;
		}

		while (x <= right) {
			if (*colourRow >= aliveStart) {
				frameBits |= bit;
			}
			bit >>= 1;
			if (bit == 0) {
				bit = bitStart;
				*frameRow = frameBits;
				frameRow++;
				frameBits = 0;
			}
			colourRow++;
			x++;
		}

		if (bit != bitStart) {
			*frameRow = frameBits;
		}

		// next row
		rowOffset += bitRowInBytes;
	}
}


// update cell occupancy for rotor and stator calculation (any frame word size)
static void updateOccupancyStrictSuperOrRuleLoaderAnyFrame(
	uint8_t *const colourGrid,
	uint16_t *const frames,
	const uint32_t bottom,
	const uint32_t left,
	const uint32_t top,
	const uint32_t right,
	const int32_t generation,
	const int32_t bitRowInBytes,
	const int32_t bitFrameInBytes,
	int32_t bitStart,
	const int32_t colourGridWidth
) {
	// alive cells mask
	const v128_t oneVec = wasm_u8x16_splat(1);

	// reverse byte order
	const v128_t reverse = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// get the frame for this generation
	uint32_t rowOffset = generation * bitFrameInBytes;

	// align row to 16 bytes
	const uint32_t align16Left = (left + 15) & ~15;
	const uint32_t align16Right = right & ~15;

	// compute the first target (either the start of a 16 byte run or if smaller the right)
	const uint32_t leftTarget = align16Left > right + 1 ? right + 1 : align16Left;
	const uint32_t leftDelta = leftTarget - left;

	for (uint32_t y = bottom; y <= top; y++) {
		// find the start of the row for this generation frame
		uint16_t *frameRow = frames + rowOffset;

		// process the left section
		uint32_t frameBits = 0;
		uint32_t x = left;
		int32_t bit = bitStart;

		// read the first cells on the row up to 16 byte alignment or right edge (whichever comes first)
		uint8_t *colourRow = colourGrid + y * colourGridWidth + x;

		while (x < leftTarget) {
			if (*colourRow & 1) {
				frameBits |= bit;
			}
			bit >>= 1;
			colourRow++;
			x++;
		}

		// do the rest of the row in 16 cell chunks
		while (x < align16Right) {
			// get the next 16 cells
			v128_t row = wasm_v128_load(colourRow);
			row = wasm_v128_and(row, oneVec);
			row = wasm_i8x16_eq(row, oneVec);
			row = wasm_i8x16_swizzle(row, reverse);
			const uint32_t mask = wasm_i8x16_bitmask(row);

			// merge the frame mask with the last one
			const uint32_t writeMask = frameBits | (mask >> leftDelta);
			*frameRow = writeMask;
			frameRow++;

			frameBits = mask << (16 - leftDelta);
			x += 16;
			colourRow += 16;
		}

		while (x <= right) {
			if (*colourRow & 1) {
				frameBits |= bit;
			}
			bit >>= 1;
			if (bit == 0) {
				bit = bitStart;
				*frameRow = frameBits;
				frameRow++;
				frameBits = 0;
			}
			colourRow++;
			x++;
		}

		if (bit != bitStart) {
			*frameRow = frameBits;
		}

		// next row
		rowOffset += bitRowInBytes;
	}
}


EMSCRIPTEN_KEEPALIVE
// update cell occupancy for rotor and stator calculation
void updateOccupancyStrict(
	uint8_t *const colourGrid,
	uint16_t *const frames,
	const uint32_t bottom,
	const uint32_t left,
	const uint32_t top,
	const uint32_t right,
	const int32_t generation,
	const int32_t bitRowInBytes,
	const int32_t bitFrameInBytes,
	int32_t bitStart,
	const int32_t aliveStart,
	const int32_t colourGridWidth
) {
	// frames are 16 bit words with the first cell in the top bit
	if (bitStart != 32768) {
		updateOccupancyStrictAnyFrame(colourGrid, frames, bottom, left, top, right, generation, bitRowInBytes, bitFrameInBytes, bitStart, aliveStart, colourGridWidth);
		return;
	}

	// alive cells
	const v128_t alive = wasm_u8x16_splat(aliveStart);

	// whole rows in 16 cell chunks, including the partial chunks at each end
	// (cells outside the box in those chunks are read but not used)
	OCCUPANCY_ROWS(ALIVE_GE, alive);
}


EMSCRIPTEN_KEEPALIVE
// update cell occupancy for rotor and stator calculation
void updateOccupancyStrictSuperOrRuleLoader(
	uint8_t *const colourGrid,
	uint16_t *const frames,
	const uint32_t bottom,
	const uint32_t left,
	const uint32_t top,
	const uint32_t right,
	const int32_t generation,
	const int32_t bitRowInBytes,
	const int32_t bitFrameInBytes,
	int32_t bitStart,
	const int32_t colourGridWidth
) {
	// frames are 16 bit words with the first cell in the top bit
	if (bitStart != 32768) {
		updateOccupancyStrictSuperOrRuleLoaderAnyFrame(colourGrid, frames, bottom, left, top, right, generation, bitRowInBytes, bitFrameInBytes, bitStart, colourGridWidth);
		return;
	}

	// alive cells mask
	const v128_t oneVec = wasm_u8x16_splat(1);

	// whole rows in 16 cell chunks, including the partial chunks at each end
	OCCUPANCY_ROWS(ALIVE_ODD, oneVec);
}


EMSCRIPTEN_KEEPALIVE
// update the cell counts for strict volatility
void updateCellCounts(
	uint8_t *const colourGrid,
	uint32_t *counts,
	const uint32_t bottom,
	const uint32_t left,
	const uint32_t top,
	const uint32_t right,
	const int32_t colourGridWidth,
	const int32_t aliveStart
) {
	// alive cells
	const v128_t alive = wasm_u8x16_splat(aliveStart);

	// whole rows in 16 cell chunks, including the partial chunks at each end
	COUNT_ROWS(ALIVE_GE, alive);
}


EMSCRIPTEN_KEEPALIVE
// update the cell counts for strict volatility
void updateCellCountsSuperOrRuleTree(
	uint8_t *const colourGrid,
	uint32_t *counts,
	const uint32_t bottom,
	const uint32_t left,
	const uint32_t top,
	const uint32_t right,
	const int32_t colourGridWidth
) {
	// alive cells mask
	const v128_t oneVec = wasm_u8x16_splat(1);

	// whole rows in 16 cell chunks, including the partial chunks at each end
	COUNT_ROWS(ALIVE_ODD, oneVec);
}


EMSCRIPTEN_KEEPALIVE
// create a hash from the colour grid for two state algo
void getHashTwoState(
	uint8_t *const colourGrid,
	const uint32_t bottom,
	const uint32_t left,
	const uint32_t top,
	const uint32_t right,
	const int32_t colourGridWidth,
	const int32_t aliveStart,
	uint32_t *const shared
) {
	const uint32_t factor = 1000003;
	const uint32_t primeX = 19349663;
	const uint32_t primeY = 73856093;
	uint32_t hash = 31415962;

	const uint32_t factor2 = 3000077;
	const uint32_t primeX2 = 60000047;
	const uint32_t primeY2 = 45230483;
	uint32_t hash2 = 27182818;

	// alive cells
	const v128_t alive = wasm_u8x16_splat(aliveStart);

	// align left to 16 bytes
	const uint32_t align16Left = left & ~15;

	// get the starting offset in the colour grid
	uint8_t *colourRow = colourGrid + bottom * colourGridWidth + align16Left;

	// get offset to next row
	const uint32_t rowOffset = colourGridWidth - ((((right - align16Left) >> 4) + 1) << 4);

	// process each row in the bounding box
	for (uint32_t y = bottom; y <= top; y++) {
		const uint32_t yshift = y - bottom;
		const uint32_t yPrime = yshift * primeY;
		const uint32_t yPrime2 = yshift * primeY2;

		// process each 16 byte chunk in the row
		for (uint32_t x = align16Left; x <= right; x += 16) {
			// load 16 bytes and check if alive
			v128_t row = wasm_v128_load(colourRow);
			row = wasm_u8x16_ge(row, alive);
			uint16_t mask = wasm_i8x16_bitmask(row);

			// if chunk is dead, skip xshift and base multiplications entirely
			if (mask) {
				const uint32_t xshift = x - left;

				// hoist the base X multiplication out of the ctz loop
				const uint32_t xBase1 = xshift * primeX;
				const uint32_t xBase2 = xshift * primeX2;

				while (mask) {
					uint32_t i = __builtin_ctz(mask);
					hash = (hash * factor) ^ (yPrime ^ (xBase1 + i * primeX));
					hash2 = (hash2 * factor2) ^ (yPrime2 ^ (xBase2 + i * primeX2));
					mask &= (mask - 1);
				}
			}

			// next chunk
			colourRow += 16;
		}

		// next row
		colourRow += rowOffset;
	}

	// return data to JS
	shared[0] = hash;
	shared[1] = hash2;
}


EMSCRIPTEN_KEEPALIVE
// create a hash from the colour grid for Super algo
void getHashSuper(
	uint8_t *const colourGrid,
	const uint32_t bottom,
	const uint32_t left,
	const uint32_t top,
	const uint32_t right,
	const int32_t colourGridWidth,
	uint32_t *const shared
) {
	const uint64_t factor = 1000003;
	const uint64_t primeX = 19349663;
	const uint64_t primeY = 73856093;
	uint64_t hash = 31415962;

	const uint64_t factor2 = 3000077;
	const uint64_t primeX2 = 60000047;
	const uint64_t primeY2 = 45230483;
	uint64_t hash2 = 27182818;

	// alive cells
	const v128_t alive = wasm_u8x16_splat(1);

	// state 6 cells
	const v128_t state6 = wasm_u8x16_splat(6);

	// align left to 16 bytes
	// we can read bytes to the left or right of the box since none of them will be alive so won't change the hash value
	const uint32_t align16Left = left & ~15;

	// get the starting offset in the colour grid
	uint8_t *colourRow = colourGrid + bottom * colourGridWidth + align16Left;

	// get offset to next row
	uint32_t rowOffset = colourGridWidth - ((((right - align16Left) >> 4) + 1) << 4);

	// process each row in the bounding box
	for (uint32_t y = bottom; y <= top; y++) {
		uint32_t yshift = y - bottom;
		uint64_t yPrime = yshift * primeY;
		uint64_t yPrime2 = yshift * primeY2;

		// process each 16 byte chunk in the row
		for (uint32_t x = align16Left; x <= right; x += 16) {
			// load 16 bytes
			v128_t row = wasm_v128_load(colourRow);

			// check if each cell is alive
			v128_t aliveCells = wasm_v128_and(row, alive);
			aliveCells = wasm_i8x16_eq(aliveCells, alive);

			// check for state 6 cells
			v128_t ov6Row = wasm_i8x16_eq(row, state6);

			// combine the alive and state 6 cells
			row = wasm_v128_or(aliveCells, ov6Row);

			// get the results as a bitmask
			uint16_t mask = wasm_i8x16_bitmask(row);

			// iterate over the alive bits in the mask
			const uint32_t xshift = x - left;

			while (mask) {
				uint32_t i = __builtin_ctz(mask);
				hash = (hash * factor) ^ (yPrime ^ ((xshift + i) * primeX));
				hash2 = (hash2 * factor2) ^ (yPrime2 ^ ((xshift + i) * primeX2));
				if (*(colourRow + i) == 6) {
					hash = (hash * factor) ^ 6;
					hash2 = (hash2 * factor2) ^ 6;
				}
				mask &= (mask - 1);
			}

			// next chunk
			colourRow += 16;
		}

		// next row
		colourRow += rowOffset;
	}

	// return data to JS
	shared[0] = (uint32_t)hash;
	shared[1] = (uint32_t)hash2;
}


EMSCRIPTEN_KEEPALIVE
// create a hash from the colour grid for [R]History algo
void getHashLifeHistory(
	uint8_t *const colourGrid,
	uint8_t *const overlayGrid,
	const uint32_t bottom,
	const uint32_t left,
	const uint32_t top,
	const uint32_t right,
	const int32_t colourGridWidth,
	const int32_t aliveStart,
	const int32_t state6,
	uint32_t *const shared
) {
	const uint64_t factor = 1000003;
	const uint64_t primeX = 19349663;
	const uint64_t primeY = 73856093;
	uint64_t hash = 31415962;

	const uint64_t factor2 = 3000077;
	const uint64_t primeX2 = 60000047;
	const uint64_t primeY2 = 45230483;
	uint64_t hash2 = 27182818;

	// alive cells
	const v128_t alive = wasm_u8x16_splat(aliveStart);

	// overlay state 6 cells
	const v128_t overlay6 = wasm_u8x16_splat(state6);

	// align left to 16 bytes
	// we can read bytes to the left or right of the box since none of them will be alive so won't change the hash value
	const uint32_t align16Left = left & ~15;

	// get the starting offset in the colour grid
	uint8_t *colourRow = colourGrid + bottom * colourGridWidth + align16Left;
	uint8_t *overlayRow = overlayGrid + bottom * colourGridWidth + align16Left;

	// get offset to next row
	uint32_t rowOffset = colourGridWidth - ((((right - align16Left) >> 4) + 1) << 4);

	// process each row in the bounding box
	for (uint32_t y = bottom; y <= top; y++) {
		uint32_t yshift = y - bottom;
		uint64_t yPrime = yshift * primeY;
		uint64_t yPrime2 = yshift * primeY2;

		// process each 16 byte chunk in the row
		for (uint32_t x = align16Left; x <= right; x += 16) {
			// load 16 bytes
			v128_t row = wasm_v128_load(colourRow);

			// check if each cell is alive
			row = wasm_u8x16_ge(row, alive);

			// check for overlay state 6 cells
			v128_t ov6Row = wasm_v128_load(overlayRow);
			ov6Row = wasm_i8x16_eq(ov6Row, overlay6);

			// combine the alive and overlay 6 cells
			row = wasm_v128_or(row, ov6Row);

			// get the results as a bitmask
			uint16_t mask = wasm_i8x16_bitmask(row);

			// iterate over the alive bits in the mask
			const uint32_t xshift = x - left;

			while (mask) {
				uint32_t i = __builtin_ctz(mask);
				hash = (hash * factor) ^ (yPrime ^ ((xshift + i) * primeX));
				hash2 = (hash2 * factor2) ^ (yPrime2 ^ ((xshift + i) * primeX2));
				if (*(overlayRow + i) == state6) {
					hash = (hash * factor) ^ 6;
					hash2 = (hash2 * factor2) ^ 6;
				}
				mask &= (mask - 1);
			}

			// next chunk
			colourRow += 16;
			overlayRow += 16;
		}

		// next row
		colourRow += rowOffset;
		overlayRow += rowOffset;
	}

	// return data to JS
	shared[0] = (uint32_t)hash;
	shared[1] = (uint32_t)hash2;
}


EMSCRIPTEN_KEEPALIVE
// create a hash from the colour grid for RuleLoader, PCA or Extended
void getHashRuleLoaderOrPCAOrExtended(
	uint8_t *const colourGrid,
	const uint32_t bottom,
	const uint32_t left,
	const uint32_t top,
	const uint32_t right,
	const int32_t colourGridWidth,
	const uint32_t historyStates,
	uint32_t *const shared
) {
	const uint64_t factor = 1000003;
	const uint64_t primeX = 19349663;
	const uint64_t primeY = 73856093;
	uint64_t hash = 31415962;

	const uint64_t factor2 = 3000077;
	const uint64_t primeX2 = 60000047;
	const uint64_t primeY2 = 45230483;
	uint64_t hash2 = 27182818;

	// alive cells offset
	const v128_t history = wasm_u8x16_splat(historyStates);

	// align left to 16 bytes
	// we can read bytes to the left or right of the box since none of them will be alive so won't change the hash value
	const uint32_t align16Left = left & ~15;

	// get the starting offset in the colour grid
	uint8_t *colourRow = colourGrid + bottom * colourGridWidth + align16Left;

	// get offset to next row
	uint32_t rowOffset = colourGridWidth - ((((right - align16Left) >> 4) + 1) << 4);

	// process each row in the bounding box
	for (uint32_t y = bottom; y <= top; y++) {
		uint32_t yshift = y - bottom;
		uint64_t yPrime = yshift * primeY;
		uint64_t yPrime2 = yshift * primeY2;

		// process each 16 byte chunk in the row
		for (uint32_t x = align16Left; x <= right; x += 16) {
			// load 16 bytes
			v128_t row = wasm_v128_load(colourRow);

			// check if each cell is alive
			row = wasm_u8x16_gt(row, history);

			// get the results as a bitmask
			uint16_t mask = wasm_i8x16_bitmask(row);

			// iterate over the alive bits in the mask
			const uint32_t xshift = x - left;

			while (mask) {
				uint32_t i = __builtin_ctz(mask);
				hash = (hash * factor) ^ (yPrime ^ ((xshift + i) * primeX));
				hash2 = (hash2 * factor2) ^ (yPrime2 ^ ((xshift + i) * primeX2));
				hash = (hash * factor) ^ (*(colourRow + i) - historyStates);
				hash2 = (hash2 * factor2) ^ (*(colourRow + i) - historyStates);
				mask &= (mask - 1);
			}

			// next chunk
			colourRow += 16;
		}

		// next row
		colourRow += rowOffset;
	}

	// return data to JS
	shared[0] = (uint32_t)hash;
	shared[1] = (uint32_t)hash2;
}


EMSCRIPTEN_KEEPALIVE
// create a hash from the colour grid for Generations
void getHashGenerations(
	uint8_t *const colourGrid,
	const uint32_t bottom,
	const uint32_t left,
	const uint32_t top,
	const uint32_t right,
	const int32_t colourGridWidth,
	const uint32_t historyStates,
	const uint32_t numStates,
	uint32_t *const shared
) {
	const uint64_t factor = 1000003;
	const uint64_t primeX = 19349663;
	const uint64_t primeY = 73856093;
	uint64_t hash = 31415962;

	const uint64_t factor2 = 3000077;
	const uint64_t primeX2 = 60000047;
	const uint64_t primeY2 = 45230483;
	uint64_t hash2 = 27182818;

	// alive cells offset
	const v128_t history = wasm_u8x16_splat(historyStates);

	// align left to 16 bytes
	// we can read bytes to the left or right of the box since none of them will be alive so won't change the hash value
	const uint32_t align16Left = left & ~15;

	// get the starting offset in the colour grid
	uint8_t *colourRow = colourGrid + bottom * colourGridWidth + align16Left;

	// get offset to next row
	uint32_t rowOffset = colourGridWidth - ((((right - align16Left) >> 4) + 1) << 4);

	// process each row in the bounding box
	for (uint32_t y = bottom; y <= top; y++) {
		uint32_t yshift = y - bottom;
		uint64_t yPrime = yshift * primeY;
		uint64_t yPrime2 = yshift * primeY2;

		// process each 16 byte chunk in the row
		for (uint32_t x = align16Left; x <= right; x += 16) {
			// load 16 bytes
			v128_t row = wasm_v128_load(colourRow);

			// check if each cell is alive
			row = wasm_u8x16_gt(row, history);

			// get the results as a bitmask
			uint16_t mask = wasm_i8x16_bitmask(row);

			// iterate over the alive bits in the mask
			const uint32_t xshift = x - left;

			while (mask) {
				uint32_t i = __builtin_ctz(mask);
				hash = (hash * factor) ^ (yPrime ^ ((xshift + i) * primeX));
				hash2 = (hash2 * factor2) ^ (yPrime2 ^ ((xshift + i) * primeX2));
				hash = (hash * factor) ^ (numStates - (*(colourRow + i) - historyStates));
				hash2 = (hash2 * factor2) ^ (numStates - (*(colourRow + i) - historyStates));
				mask &= (mask - 1);
			}

			// next chunk
			colourRow += 16;
		}

		// next row
		colourRow += rowOffset;
	}

	// return data to JS
	shared[0] = (uint32_t)hash;
	shared[1] = (uint32_t)hash2;
}
