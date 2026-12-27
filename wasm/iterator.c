// LifeViewer WebAssembly functions
// Faster versions of LifeViewer functions implemented using WebAssembly SIMD Intrinstics
// See: https://emscripten.org/docs/porting/simd.html#webassembly-simd-intrinsics
//
// Iterators
//	convertToPens2 (Life-like)
//	convertToPensAge (Life-like)
//	convertToPensNeighbours (Life-like)
//	nextGeneration (Life-like)
//	nextGenerationGenerations (Generations)
//	nextGenerationSuperMoore (Super, Moore)
//	nextGenerationSuperHex (Super, Hex)
//	nextGenerationSuperVN (Super, von Neumann)
//	nextGenerationInvestigatorMoore (Investigator, Moore)
//	nextGenerationInvestigatorHex (Investigator, Hex)
//	nextGenerationInvestigatorVN (Investigator, von Neumann)
//	nextGenerationRuleTreeMoore (RuleTree, Moore)
//	nextGenerationRuleTreeMoorePartial4 (RuleTree, Moore)
//	nextGenerationRuleTreeVN (RuleTree, von Neumann)
//	nextGenerationRuleTableMoore (RuleTable, Moore)
//	nextGenerationRuleTableHex (RuleTable, Hex)
//	nextGenerationRuleTableVN (RuleTable, von Neumann)
//	nextGenerationRuleLoaderMooreLookupN (RuleLoader, Moore)
//	nextGenerationRuleLoaderVNLookupN (RuleLoader, von Neumann)
//	nextGenerationRuleLoaderHexLookupN (RuleLoader, Hex)
//	resetColourGridNormal (Life-like)
//	resetPopulationBit (Life-like)
//	resetBoxesBit (Life-like)
//	shrinkTileGrid (Life-like)

// TODO:
//	check grid boundaries in convertToPensNeighbours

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

// change-driven tile skip (RuleTree, RuleTable and RuleLoader iterators)
#define SKIP_HEADER 8
#define SKIP_TILE_WORDS 3
#define SKIP_GROUP_WORDS 17
#define SKIP_DIRTY 1
#define SKIP_PROCESSED 2
#define SKIP_KERNEL_LIFE 20
#define SKIP_PREV 4
#define SKIP_LIFE_TILE_WORDS 8
#define SKIP_LIFE_GROUP_WORDS (2 * SKIP_GROUP_WORDS)
#define SKIP_LIFE_PAUSE 16

// row and cell level skip (RuleTree, RuleLoader lookup and RuleTable, von Neumann and Moore): busy fallback
// when more than a kernel specific fraction of the occupied tiles' rows had to be computed in a generation, the plain kernel
// runs for SKIP_BUSY_START generations (doubling while the pattern stays busy, up to SKIP_BUSY_MAX) before the skip state is
// rebuilt and measured again; patterns with fewer than SKIP_BUSY_MIN_ROWS occupied rows never fall back
#define SKIP_BUSY_MIN_ROWS 4096
#define SKIP_BUSY_START 8
#define SKIP_BUSY_MAX 64
#define SKIP_LIFE_MIN_CLEAN 3
// row skip kernels: generations without an occupancy change before the grid totals are saved for reuse
#define SKIP_STABLE 8
// generations without an occupancy change after which both tile grids, the tile history and the died grid are known to be up to
// date, so are neither checked nor written again (anything outside the iterator that changes them must invalidate the skip, or
// put the count back to SKIP_STABLE as markSkipTiles() does)
#define SKIP_SETTLED (SKIP_STABLE + 3)


// add the cached contribution of a 16 tile group to the grid totals (used by the row skip kernels)
// returns the group's tiles where all cells died
static inline uint32_t addSkipGroup(uint32_t *const gc, const uint32_t tw, uint16_t *const nextTileRow, uint16_t *const belowNextTileRow, uint16_t *const aboveNextTileRow,
	uint16_t *const diedRow, uint16_t *const columnOccupied16, uint16_t *const rowOccupied, uint32_t *const population) {
	*population += gc[2];
	*rowOccupied |= (uint16_t)gc[3];
	{
		uint16_t *const co = columnOccupied16 + (tw << 4);
		wasm_v128_store(co, wasm_v128_or(wasm_v128_load(co), wasm_v128_load(gc + 9)));
		wasm_v128_store(co + 8, wasm_v128_or(wasm_v128_load(co + 8), wasm_v128_load(gc + 13)));
	}
	nextTileRow[tw] |= gc[4];
	belowNextTileRow[tw] |= gc[5];
	aboveNextTileRow[tw] |= gc[6];
	const uint32_t sp = gc[7];
	if (sp & 21) {
		// spill into the group to the left (only set when there is one)
		nextTileRow[tw - 1] |= sp & 1;
		belowNextTileRow[tw - 1] |= (sp >> 2) & 1;
		aboveNextTileRow[tw - 1] |= (sp >> 4) & 1;
	}
	if (sp & 42) {
		// spill into the group to the right (only set when there is one)
		nextTileRow[tw + 1] |= (sp & 2) << 14;
		belowNextTileRow[tw + 1] |= (sp & 8) << 12;
		aboveNextTileRow[tw + 1] |= (sp & 32) << 10;
	}
	// tiles where all cells died in this generation
	const uint32_t died = gc[8];
	diedRow[tw] = (uint16_t)died;
	gc[8] = 0;
	return died;
}


// the end of the module's static data and stack (the linker's __heap_base): JavaScript allocations must start above it
extern unsigned char __heap_base;

EMSCRIPTEN_KEEPALIVE
uint32_t getHeapBase(
	void
) {
	return (uint32_t)(uintptr_t)&__heap_base;
}


// expand 16 cells from the bit grid (bit 15 is the leftmost cell) to 16 lanes: 255 for an alive cell, 0 for a dead one
static inline v128_t expandBits16(const uint32_t bits) {
	const v128_t bytes = wasm_i8x16_swizzle(wasm_i16x8_splat(bits), wasm_u8x16_make(1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0));
	return wasm_i8x16_ne(wasm_v128_and(bytes, wasm_u8x16_make(128, 64, 32, 16, 8, 4, 2, 1, 128, 64, 32, 16, 8, 4, 2, 1)), wasm_u8x16_splat(0));
}

// update bounding box from the column and row occupancy arrays and append to shared memory, return next shared memory slot
uint32_t* updateBoundingBox(
	const uint16_t *const columnOccupied16,
	const int32_t columnOccupiedWidth,
	const uint16_t *const rowOccupied16,
	const int32_t rowOccupiedWidth,
	const int32_t width,
	const int32_t height,
	uint32_t *shared
) {
	// new box extent
	int32_t newBottomY = height;
	int32_t newTopY = -1;
	int32_t newLeftX = width;
	int32_t newRightX = -1;

	// update bounding box
	for (int32_t tw = 0; tw < columnOccupiedWidth; tw++) {
		if (columnOccupied16[tw]) {
			if (tw < newLeftX) {
				newLeftX = tw;
			}
			if (tw > newRightX) {
				newRightX = tw;
			}
		}
	}

	for (int32_t th = 0; th < rowOccupiedWidth; th++) {
		if (rowOccupied16[th]) {
			if (th < newBottomY) {
				newBottomY = th;
			}
			if (th > newTopY) {
				newTopY = th;
			}
		}
	}

	// convert new width to pixels
	newLeftX = (newLeftX << 4) + (__builtin_clz(columnOccupied16[newLeftX]) - 16);
	newRightX = (newRightX << 4) + (15 - __builtin_ctz(columnOccupied16[newRightX]));

	// convert new height to pixels
	newBottomY = (newBottomY << 4) + (__builtin_clz(rowOccupied16[newBottomY]) - 16);
	newTopY = (newTopY << 4) + (15 - __builtin_ctz(rowOccupied16[newTopY]));

	// ensure the box is not blank
	if (newTopY < 0) {
		newTopY = height - 1;
	}
	if (newBottomY >= height) {
		newBottomY = 0;
	}
	if (newLeftX >= width) {
		newLeftX = 0;
	}
	if (newRightX < 0) {
		newRightX = width - 1;
	}

	// clip to the screen
	if (newTopY > height - 1) {
		newTopY = height - 1;
	}
	if (newBottomY < 0) {
		newBottomY = 0;
	}
	if (newLeftX < 0) {
		newLeftX = 0;
	}
	if (newRightX > width - 1) {
		newRightX = width - 1;
	}

	// return data to JS
	*shared++ = newLeftX;
	*shared++ = newBottomY;
	*shared++ = newRightX;
	*shared++ = newTopY;

	return shared;
}

// index of the first and last non-zero entries of a uint16 array (first = n and last = -1 if all are zero)
static inline void firstLastNonZero16(const uint16_t *const a, const int32_t n, int32_t *const first, int32_t *const last) {
	const v128_t zeroVec = wasm_i16x8_splat(0);
	int32_t f = n, l = -1, i = 0;
	for (; i + 8 <= n; i += 8) {
		const uint32_t m = wasm_i16x8_bitmask(wasm_i16x8_ne(wasm_v128_load(a + i), zeroVec));
		if (m) {
			if (f == n) f = i + __builtin_ctz(m);
			l = i + 31 - __builtin_clz(m);
		}
	}
	for (; i < n; i++) {
		if (a[i]) {
			if (f == n) f = i;
			l = i;
		}
	}
	*first = f;
	*last = l;
}

// updateBoundingBox with a SIMD search for the occupied columns and rows (same results)
static uint32_t* updateBoundingBoxSIMD(
	const uint16_t *const columnOccupied16,
	const int32_t columnOccupiedWidth,
	const uint16_t *const rowOccupied16,
	const int32_t rowOccupiedWidth,
	const int32_t width,
	const int32_t height,
	uint32_t *shared
) {
	int32_t newLeftX, newRightX, newBottomY, newTopY;

	firstLastNonZero16(columnOccupied16, columnOccupiedWidth, &newLeftX, &newRightX);
	firstLastNonZero16(rowOccupied16, rowOccupiedWidth, &newBottomY, &newTopY);
	if (newLeftX == columnOccupiedWidth) newLeftX = width;
	if (newBottomY == rowOccupiedWidth) newBottomY = height;

	// convert new width to pixels
	newLeftX = (newLeftX << 4) + (__builtin_clz(columnOccupied16[newLeftX]) - 16);
	newRightX = (newRightX << 4) + (15 - __builtin_ctz(columnOccupied16[newRightX]));

	// convert new height to pixels
	newBottomY = (newBottomY << 4) + (__builtin_clz(rowOccupied16[newBottomY]) - 16);
	newTopY = (newTopY << 4) + (15 - __builtin_ctz(rowOccupied16[newTopY]));

	// ensure the box is not blank
	if (newTopY < 0) {
		newTopY = height - 1;
	}
	if (newBottomY >= height) {
		newBottomY = 0;
	}
	if (newLeftX >= width) {
		newLeftX = 0;
	}
	if (newRightX < 0) {
		newRightX = width - 1;
	}

	// clip to the screen
	if (newTopY > height - 1) {
		newTopY = height - 1;
	}
	if (newBottomY < 0) {
		newBottomY = 0;
	}
	if (newLeftX < 0) {
		newLeftX = 0;
	}
	if (newRightX > width - 1) {
		newRightX = width - 1;
	}

	// return data to JS
	*shared++ = newLeftX;
	*shared++ = newBottomY;
	*shared++ = newRightX;
	*shared++ = newTopY;

	return shared;
}


EMSCRIPTEN_KEEPALIVE
// shrink the tile grid to the pattern
void shrinkTileGrid(
	uint16_t *const grid,
	const uint32_t gridWidth,
	uint16_t *const tileGrid,
	uint16_t *const nextTileGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridWholeBytes,
	const uint32_t leftMask,
	const uint32_t rightMask,
	const uint32_t ySize,
	const uint32_t tileX,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileWidth,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	const uint32_t width
) {
	uint32_t belowNextTiles, aboveNextTiles;

	// tile width in 16 bit chunks
	const uint32_t xSize = tileX >> 1;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// width of the grid in 16 bit chunks
	const uint32_t width16 = width >> 4;

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridWholeBytes);

	// scan each row of tiles
	uint32_t bottomY = 0;

	for (uint32_t th = 0; th < tileRows; th++) {
		uint32_t leftX = 0;

		// get the tile row
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = tileRow[tw];
			uint32_t currentX = leftX;

			// check if any are occupied
			if (tiles) {
				// get the destination (with any set because of edges)
				uint32_t nextTiles = nextTileRow[tw];
				belowNextTiles = belowNextTileRow[tw];
				aboveNextTiles = aboveNextTileRow[tw];

				// compute next generation for each set tile
				while (tiles) {
					// get the next alive tile in the set
					uint32_t b = 31 - __builtin_clz(tiles);
					tiles &= ~(1 <<  b);

					leftX = currentX + xSize * (15 - b);

					// combine the tile's rows without branches: the bottom row, the top row and all of them
					const uint16_t *gridRow = grid + bottomY * gridWidth + leftX;
					const uint32_t first = *gridRow;
					uint32_t all = first;
					for (uint32_t r = 1; r < ySize - 1; r++) {
						all |= gridRow[r * gridWidth];
					}
					const uint32_t last = gridRow[(ySize - 1) * gridWidth];
					all |= last;

					// check if the source was alive
					if (all) {
						// edge flags (as the row by row version sets them)
						uint32_t neighbours = 0;
						if (all & leftMask) {
							neighbours |= leftSet;
						}
						if (all & rightMask) {
							neighbours |= rightSet;
						}
						if (first) {
							neighbours |= bottomSet;
							if (first & leftMask) {
								neighbours |= bottomLeftSet;
							}
							if (first & rightMask) {
								neighbours |= bottomRightSet;
							}
						}
						if (last) {
							neighbours |= topSet;
							if (last & leftMask) {
								neighbours |= topLeftSet;
							}
							if (last & rightMask) {
								neighbours |= topRightSet;
							}
						}

						// update
						nextTiles |= (1 << b);

						// check whether left edge occupied
						if (neighbours & leftSet) {
							if (b < 15) {
								nextTiles |= (1 << (b + 1));
							} else {
								// set in previous set if not at left edge
								if ((tw > 0) && (leftX > 0)) {
									nextTileRow[tw - 1] |= 1;
								}
							}
						}

						// check whether right edge occupied
						if (neighbours & rightSet) {
							if (b > 0) {
								nextTiles |= (1 << (b - 1));
							} else {
								// set carry over to go into next set if not at right edge
								if ((tw < tileCols16 - 1) && (leftX < width16 - 1)) {
									nextTileRow[tw + 1] |= (1 << 15);
								}
							}
						}

						// check whether bottom edge occupied
						if (neighbours & bottomSet) {
							// set in lower tile set
							belowNextTiles |= (1 << b);
						}

						// check whether top edge occupied
						if (neighbours & topSet) {
							// set in upper tile set
							aboveNextTiles |= (1 << b);
						}

						// check whether bottom left occupied
						if (neighbours & bottomLeftSet) {
							if (b < 15) {
								belowNextTiles |= (1 << (b + 1));
							} else {
								if ((tw > 0) && (leftX > 0)) {
									belowNextTileRow[tw - 1] |= 1;
								}
							}
						}

						// check whether bottom right occupied
						if (neighbours & bottomRightSet) {
							if (b > 0) {
								belowNextTiles |= (1 << (b - 1));
							} else {
								if ((tw < tileCols16 - 1) && (leftX < width16 - 1)) {
									belowNextTileRow[tw + 1] |= (1 << 15);
								}
							}
						}

						// check whether top left occupied
						if (neighbours & topLeftSet) {
							if (b < 15) {
								aboveNextTiles |= (1 << (b + 1));
							} else {
								if ((tw > 0) && (leftX > 0)) {
									aboveNextTileRow[tw - 1] |= 1;
								}
							}
						}

						// check whether top right occupied
						if (neighbours & topRightSet) {
							if (b > 0) {
								aboveNextTiles |= (1 << (b - 1));
							} else {
								if ((tw < tileCols16 - 1) && (leftX < width16 - 1)) {
									aboveNextTileRow[tw + 1] |= (1 << 15);
								}
							}
						}
					}
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			}

			// next tile set
			leftX = currentX + (xSize << 4);
		}

		// next tile rows
		bottomY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileWidth * sizeof(*blankTileRow));
}


EMSCRIPTEN_KEEPALIVE
// reset the bounding box from the bit grid
void resetBoxesBit(
	uint16_t *const grid,
	const uint32_t gridWidth,
	uint16_t *const tileGrid,
	uint16_t *const nextTileGrid,
	const uint32_t tileGridWidth,
	uint16_t *const columnOccupied16,
	const int32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const int32_t rowOccupiedWidth,
	const int32_t width,
	const int32_t height,
	const int32_t tilePower,
	const uint32_t shrinkNeeded,
	uint32_t *shared
) {
	// bounding box
	int32_t bottomY = height;
	int32_t topY = -1;
	int32_t leftX, rightX;

	// width in 16 bit chunks
	const int32_t w16 = width >> 4;

	// part of each row done 8 words at a time
	const int32_t w16Vec = w16 & ~7;

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// check each row
	uint32_t gridAlive = 0;

	for (int32_t h = 0; h < height; h++) {
		uint16_t *gridRow = grid + h * gridWidth;

		// combine the row into the column flags 8 words at a time
		v128_t rowAliveVec = wasm_i16x8_splat(0);
		int32_t w = 0;
		for (; w < w16Vec; w += 8) {
			const v128_t input = wasm_v128_load(gridRow + w);
			rowAliveVec = wasm_v128_or(rowAliveVec, input);
			wasm_v128_store(columnOccupied16 + w, wasm_v128_or(wasm_v128_load(columnOccupied16 + w), input));
		}
		uint32_t rowAlive = wasm_v128_any_true(rowAliveVec);
		for (; w < w16; w++) {
			const uint32_t input = gridRow[w];
			rowAlive |= input;
			columnOccupied16[w] |= input;
		}

		// check if the row was alive
		if (rowAlive) {
			if (h < bottomY) {
				bottomY = h;
			}
			if (h > topY) {
				topY = h;
			}
			gridAlive |= rowAlive;
		}
	}

	// check if there were any cells
	if (gridAlive) {
		// update the bounding box
		(void) updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);

		// use rows calculated above
		shared[1] = bottomY;
		shared[3] = topY;
	} else {
		// set the box to the middle
		shared[0] = width >> 1;
		shared[1] = height >> 1;
		shared[2] = shared[0];
		shared[3] = shared[1];
	}

	leftX = shared[0] >> (tilePower + 4);
	bottomY = shared[1] >> tilePower;
	rightX = shared[2] >> (tilePower + 4);
	topY = shared[3] >> tilePower;

	uint16_t *fillGrid = shrinkNeeded ? tileGrid : nextTileGrid;

	for (int32_t h = bottomY; h <= topY; h++) {
		uint16_t *tileRow = fillGrid + h * tileGridWidth + leftX;

		for (int32_t w = leftX; w <= rightX; w++) {
			*tileRow = 65535;
			tileRow++;
		}
	}
}


EMSCRIPTEN_KEEPALIVE
// reset the population from the bit grid
uint32_t resetPopulationBit(
	uint32_t *const grid,
	uint32_t gridWidth,
	uint32_t leftX,
	const uint32_t bottomY,
	uint32_t rightX,
	const uint32_t topY
) {
	// population count
	uint32_t population = 0;

	// convert x coordinates to 32 cell chunks
	leftX >>= 5;
	rightX >>= 5;
	gridWidth >>= 1;

	// 4 words (128 cells) at a time: counts per byte, widened to 32 bit lanes
	v128_t countVec = wasm_i32x4_splat(0);

	for (uint32_t y = bottomY; y <= topY; y++) {
		uint32_t *gridRow = grid + y * gridWidth;
		uint32_t x = leftX;

		for (; x + 4 <= rightX + 1; x += 4) {
			const v128_t bytes = wasm_i8x16_popcnt(wasm_v128_load(gridRow + x));
			countVec = wasm_i32x4_add(countVec, wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(bytes)));
		}
		for (; x <= rightX; x++) {
			population += __builtin_popcount(*(gridRow + x));
		}
	}

	population += wasm_i32x4_extract_lane(countVec, 0) + wasm_i32x4_extract_lane(countVec, 1) + wasm_i32x4_extract_lane(countVec, 2) + wasm_i32x4_extract_lane(countVec, 3);

	return population;
}


EMSCRIPTEN_KEEPALIVE
// reset the initial colour grid from the bit grid for the normal renderer
void resetColourGridNormal(
	uint16_t *const grid,
	const uint32_t gridWidth,
	uint8_t *colourGrid,
	const uint32_t colourGridWidth,
	const uint32_t alive,
	uint32_t leftX,
	const uint32_t bottomY,
	uint32_t rightX,
	const uint32_t topY
) {
	// vector constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t aliveVec = wasm_u8x16_splat(alive);
	const v128_t maskVec = wasm_u64x2_splat(0x0102040810204080);	// mask to isolate cell bits

	// convert x coordinates to 16 cell chunks
	leftX >>= 4;
	rightX >>= 4;

	for (uint32_t y = bottomY; y <= topY; y++) {
		uint16_t *gridRow = grid + y * gridWidth;
		uint8_t *colourGridRow = colourGrid + y * colourGridWidth + (leftX << 4);

		for (uint32_t x = leftX; x <= rightX; x++) {
			// get the next 16 cells from the bit grid
			uint16_t bitCells = *(gridRow + x);

			if (bitCells) {
				// splat the upper and lower cell 8 bits across lanes
				// cells stores the lower 8 bits in the first byte and the upper in the second byte
				v128_t lower = wasm_u8x16_splat(bitCells >> 8);
				v128_t cells = wasm_u8x16_splat(bitCells & 0xff);

				// combine upper and lower into a single 128-bit vector
				cells = wasm_v8x16_shuffle(lower, cells, 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23);

				// apply the bitmask to isolate individual bits in each lane
				cells = wasm_v128_and(cells, maskVec);

				// test for zero or non-zero in each lane to create 0 or 255
				cells = wasm_u8x16_gt(cells, zeroVec);

				// convert non-zero to 64
				cells = wasm_v128_and(cells, aliveVec);

				// store
				wasm_v128_store(colourGridRow, cells);
			} else {
				wasm_v128_store(colourGridRow, zeroVec);
			}

			colourGridRow += 16;
		}
	}
}


EMSCRIPTEN_KEEPALIVE
// update the pens from the grid using alive or dead
void convertToPens2(
	uint8_t *const colourGrid,
	uint16_t *const colourTileHistoryGrid,
	uint16_t *const colourTileGrid,
	const int32_t tileY,
	const int32_t tileX,
	const int32_t tileRows,
	const int32_t tileCols,
	uint16_t *const grid,
	uint16_t *const tileGrid,
	const int32_t colourGridWidth
) {
	uint32_t bottomY = 0, topY = tileY;
	uint32_t tileRowOffset = 0;

	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;

	const uint32_t tileGridWidth = colourGridWidth >> 8;
	const uint32_t gridWidth = colourGridWidth >> 4;

	const v128_t zero = wasm_u8x16_splat(0);				// zero
	const v128_t penBaseSet = wasm_u8x16_splat(64);			// base pen color for newly set cells
	const v128_t mask = wasm_u64x2_splat(0x0102040810204080);	// mask to isolate cell bits

	// find each occupied tile
	for (int32_t th = 0; th < tileRows; th++) {
		uint32_t leftX = 0;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group
			uint16_t tiles = tileGrid[tw + tileRowOffset] | colourTileGrid[tw + tileRowOffset];
			uint16_t nextTiles = 0;

			// process each tile in the tile group
			while (tiles) {
				// get the next tile
				uint32_t b = 31 - __builtin_clz(tiles);
				tiles &= ~(1 << b);

				uint32_t currentX = leftX + xSize * (15 - b);
				uint32_t tileAlive = 0;

				const uint32_t colourRowOffset = (th << 4) * colourGridWidth;
				const uint32_t gridRowOffset = (th << 4) * gridWidth;

				uint32_t cr = currentX << 4;
				uint8_t *colourRow = colourGrid + cr + colourRowOffset;
				uint16_t *gridRow = grid + currentX + gridRowOffset;

				uint32_t h = bottomY;
				while (h < topY) {
					uint32_t nextCell = *gridRow;
					if (nextCell) {
						// expand the 16 bits into 16 lanes with a zero bit = 0 and a one bit = 255

						// splat the upper and lower cell 8 bits across lanes
						// cells stores the lower 8 bits in the first byte and the upper in the second byte
						v128_t lower = wasm_u8x16_splat(nextCell >> 8);
						v128_t cells = wasm_u8x16_splat(nextCell & 0xff);

						// combine upper and lower into a single 128-bit vector
						cells = wasm_v8x16_shuffle(lower, cells, 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23);

						// apply the bitmask to isolate individual bits in each lane
						cells = wasm_v128_and(cells, mask);

						// test for zero or non-zero in each lane to create 0 or 255
						cells = wasm_u8x16_gt(cells, zero);

						// convert to 64 alive, 0 dead
						cells = wasm_v128_and(cells, penBaseSet);

						// store updated pens back to memory
						wasm_v128_store(colourRow, cells);

						// update the tile alive flags
						tileAlive |= wasm_v128_any_true(cells);
					} else {
						wasm_v128_store(colourRow, zero);
					}

					h++;
					colourRow += colourGridWidth;
					gridRow += gridWidth;
				}

				// if any pens were alive then the tile is alive
				if (tileAlive) {
					nextTiles |= (1 << b);
				}
			}

			// save updated tiles
			colourTileGrid[tw + tileRowOffset] = nextTiles;
			colourTileHistoryGrid[tw + tileRowOffset] |= nextTiles;

			// next tile group
			leftX += xSize << 4;
		}

		// next tile row
		bottomY += tileY;
		topY += tileY;
		tileRowOffset += tileGridWidth;
	}
}


EMSCRIPTEN_KEEPALIVE
// update the pens from the grid using cell age
void convertToPensAge(
	uint8_t *const colourGrid,
	uint16_t *const colourTileHistoryGrid,
	uint16_t *const colourTileGrid,
	const int32_t tileY,
	const int32_t tileX,
	const int32_t tileRows,
	const int32_t tileCols,
	uint16_t *const grid,
	uint16_t *const tileGrid,
	const int32_t colourGridWidth
) {
	uint32_t tileRowOffset = 0;

	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;

	const uint32_t tileGridWidth = colourGridWidth >> 8;
	const uint32_t gridWidth = colourGridWidth >> 4;

	const v128_t zero = wasm_u8x16_splat(0);
	const v128_t penBaseSet = wasm_u8x16_splat(64);
	const v128_t penMaxSet = wasm_u8x16_splat(127);
	const v128_t penBaseClear = wasm_u8x16_splat(63);
	const v128_t one = wasm_u8x16_splat(1);

	// find each occupied tile
	for (int32_t th = 0; th < tileRows; th++) {
		uint32_t leftX = 0;

		// calculate row offsets once per tile row
		const uint32_t colourRowOffset = (th << 4) * colourGridWidth;
		const uint32_t gridRowOffset = (th << 4) * gridWidth;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			uint16_t tiles = tileGrid[tw + tileRowOffset] | colourTileGrid[tw + tileRowOffset];
			uint16_t nextTiles = 0;

			// process each tile in the tile group
			while (tiles) {
				uint32_t b = 31 - __builtin_clz(tiles);
				tiles &= ~(1 << b);

				uint32_t currentX = leftX + xSize * (15 - b);

				// prevent compiler from stalling loads
				uint8_t *restrict colourRow = colourGrid + (currentX << 4) + colourRowOffset;
				const uint16_t *restrict gridRow = grid + currentX + gridRowOffset;

				// accumulate inside loop, process outside
				v128_t tileAliveVec = zero;

				for (int32_t h = 0; h < tileY; h++) {
					const v128_t cells = expandBits16(*gridRow);
					const v128_t pens = wasm_v128_load(colourRow);

					// alive: a pen below 64 becomes 64, otherwise it goes up by one to at most 127
					const v128_t pensAlive = wasm_u8x16_max(wasm_u8x16_min(wasm_u8x16_add_sat(pens, one), penMaxSet), penBaseSet);

					// dead: a pen of 64 or more becomes 63, a pen of 2 to 63 goes down by one, 0 and 1 stay
					// (adding the all-ones compare result subtracts one)
					const v128_t pensDead = wasm_u8x16_min(wasm_i8x16_add(pens, wasm_u8x16_gt(pens, one)), penBaseClear);

					const v128_t newPens = wasm_v128_bitselect(pensAlive, pensDead, cells);
					wasm_v128_store(colourRow, newPens);

					// accumulate pens visually instead of folding them horizontally
					tileAliveVec = wasm_v128_or(tileAliveVec, newPens);

					colourRow += colourGridWidth;
					gridRow += gridWidth;
				}

				// if any lane accumulated a value > 1, the tile is alive
				if (wasm_v128_any_true(wasm_u8x16_gt(tileAliveVec, one))) {
					nextTiles |= (1 << b);
				}
			}

			// save updated tiles
			colourTileGrid[tw + tileRowOffset] = nextTiles;
			colourTileHistoryGrid[tw + tileRowOffset] |= nextTiles;

			// next tile group
			leftX += xSize << 4;
		}

		// next tile row
		tileRowOffset += tileGridWidth;
	}
}


EMSCRIPTEN_KEEPALIVE
// update the pens from the grid using neighbour count
void convertToPensNeighbours(
	uint8_t *const colourGrid,
	uint16_t *const colourTileHistoryGrid,
	uint16_t *const colourTileGrid,
	const int32_t tileY,
	const int32_t tileX,
	const int32_t tileRows,
	const int32_t tileCols,
	uint16_t *const grid,
	uint16_t *const tileGrid,
	const int32_t colourGridWidth
) {
	uint32_t bottomY = 0, topY = tileY;
	uint32_t tileRowOffset = 0;

	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;

	const uint32_t tileGridWidth = colourGridWidth >> 8;
	const uint32_t gridWidth = colourGridWidth >> 4;

	const v128_t zeroVec = wasm_u8x16_splat(0);				// zero
	const v128_t oneVec = wasm_u8x16_splat(1);				// one
	const v128_t penBaseSet = wasm_u8x16_splat(64);				// base pen color for newly set cells
	const v128_t maskVec = wasm_u64x2_splat(0x0102040810204080);	// mask to isolate cell bits
	const v128_t leftVec = wasm_u8x16_make(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 15);
	const v128_t rightVec = wasm_u8x16_make(0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14);

	// find each occupied tile
	for (int32_t th = 0; th < tileRows; th++) {
		uint32_t leftX = 0;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group
			uint16_t tiles = tileGrid[tw + tileRowOffset] | colourTileGrid[tw + tileRowOffset];
			uint16_t nextTiles = 0;

			// process each tile in the tile group
			while (tiles) {
				// get the next tile
				uint32_t b = 31 - __builtin_clz(tiles);
				tiles &= ~(1 << b);

				uint32_t currentX = leftX + xSize * (15 - b);
				uint32_t tileAlive = 0;

				const uint32_t colourRowOffset = (th << 4) * colourGridWidth;
				const uint32_t gridRowOffset = (th << 4) * gridWidth;

				uint32_t cr = currentX << 4;
				uint8_t *colourRow = colourGrid + cr + colourRowOffset;
				uint16_t *gridRow = grid + currentX + gridRowOffset;

				uint32_t h = bottomY;

				// vectors
				v128_t aboveVec;
				v128_t midVec;
				v128_t belowVec;
				v128_t lower;
				v128_t cells;
				v128_t aliveCells;
				v128_t pens;

				while (h < topY) {
					uint32_t midCells = *gridRow;

					if (midCells) {
						// expand the 16 bits into 16 lanes with a zero bit = 0 and a one bit = 255
						// splat the upper and lower cell 8 bits across lanes
						// cells stores the lower 8 bits in the first byte and the upper in the second byte
						lower = wasm_u8x16_splat(midCells >> 8);
						cells = wasm_u8x16_splat(midCells & 0xff);

						// combine upper and lower into a single 128-bit vector
						cells = wasm_v8x16_shuffle(lower, cells, 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23);

						// apply the bitmask to isolate individual bits in each lane
						cells = wasm_v128_and(cells, maskVec);

						// test for zero or non-zero in each lane to create 0 or 255
						aliveCells = wasm_u8x16_gt(cells, zeroVec);

						// get middle row as 0 or 1 in each lane
						midVec = wasm_v128_and(aliveCells, oneVec);

						// get above lanes
						uint32_t aboveCells = *(gridRow - gridWidth);
						lower = wasm_u8x16_splat(aboveCells >> 8);
						cells = wasm_u8x16_splat(aboveCells & 0xff);
						cells = wasm_v8x16_shuffle(lower, cells, 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23);
						cells = wasm_v128_and(cells, maskVec);
						cells = wasm_u8x16_gt(cells, zeroVec);
						aboveVec = wasm_v128_and(cells, oneVec);

						// get below lanes
						uint32_t belowCells = *(gridRow + gridWidth);
						lower = wasm_u8x16_splat(belowCells >> 8);
						cells = wasm_u8x16_splat(belowCells & 0xff);
						cells = wasm_v8x16_shuffle(lower, cells, 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23);
						cells = wasm_v128_and(cells, maskVec);
						cells = wasm_u8x16_gt(cells, zeroVec);
						belowVec = wasm_v128_and(cells, oneVec);

						// get x5 versions: v5 = v + (v << 2)
						v128_t above5Vec = wasm_i8x16_add(aboveVec, wasm_i8x16_shl(aboveVec, 2));
						v128_t mid5Vec = wasm_i8x16_add(midVec, wasm_i8x16_shl(midVec, 2));
						v128_t below5Vec = wasm_i8x16_add(belowVec, wasm_i8x16_shl(belowVec, 2));

						// apply the following weighted neighbourhood
						// 1 5 1
						// 5 0 5
						// 1 5 1

						// above row = shifted one lane left + shifted one lane right + lane x 5
						aboveVec = wasm_i8x16_add(
							wasm_i8x16_swizzle(aboveVec, leftVec),
							wasm_i8x16_swizzle(aboveVec, rightVec)
						);
						aboveVec = wasm_i8x16_add(aboveVec, above5Vec);

						// middle row = shifted one lane left x 5 + shifted one lane right x 5
						midVec = wasm_i8x16_add(
							wasm_i8x16_swizzle(mid5Vec, leftVec),
							wasm_i8x16_swizzle(mid5Vec, rightVec)
						);

						// below row = shifted one lane left + shiftged one lane right + lane x 5
						belowVec = wasm_i8x16_add(
							wasm_i8x16_swizzle(belowVec, leftVec),
							wasm_i8x16_swizzle(belowVec, rightVec)
						);
						belowVec = wasm_i8x16_add(belowVec, below5Vec);

						// add the three rows
						pens = wasm_i8x16_add(aboveVec, midVec);
						pens = wasm_i8x16_add(pens, belowVec);

						// add the constant
						pens = wasm_i8x16_add(pens, penBaseSet);

						// now remove any dead cells
						pens = wasm_v128_bitselect(pens, zeroVec, aliveCells);

						// handle left hand side
						if (midCells & 32768) {
							// get the existing sum from the left lane
							uint8_t sum = wasm_u8x16_extract_lane(pens, 0);

							// subtract the middle column values
							sum -= (aboveCells >> 15) + 5 * (midCells >> 15) + (belowCells >> 15);

							// add the values from the right hand column of the tile to the left
							sum += (*(gridRow - gridWidth - 1) & 1) + 5 * (*(gridRow - 1) & 1) + (*(gridRow + gridWidth - 1) & 1);

							// update the left lane
							pens = wasm_u8x16_replace_lane(pens, 0, sum);
						}

						// handle right hand side
						if (midCells & 1) {
							// get the existing sum from the right lane
							uint8_t sum = wasm_u8x16_extract_lane(pens, 15);

							// subtract the middle column values
							sum -= (aboveCells & 1) + 5 * (midCells & 1) + (belowCells & 1);

							// add the values from the left hand column of the tile to the right
							sum += (*(gridRow - gridWidth + 1) >> 15) + (*(gridRow + 1) >> 15) * 5 + (*(gridRow + gridWidth + 1) >> 15);

							// update the right lane
							pens = wasm_u8x16_replace_lane(pens, 15, sum);
						}

						// store updated pens back to memory
						wasm_v128_store(colourRow, pens);

						// update the tile alive flags
						tileAlive |= wasm_v128_any_true(pens);
					} else {
						wasm_v128_store(colourRow, zeroVec);
					}

					h++;
					colourRow += colourGridWidth;
					gridRow += gridWidth;
				}

				// if any pens were > 1 then the tile is alive
				if (tileAlive) {
					nextTiles |= (1 << b);
				}
			}

			// save updated tiles
			colourTileGrid[tw + tileRowOffset] = nextTiles;
			colourTileHistoryGrid[tw + tileRowOffset] |= nextTiles;

			// next tile group
			leftX += xSize << 4;
		}

		// next tile row
		bottomY += tileY;
		topY += tileY;
		tileRowOffset += tileGridWidth;
	}
}


EMSCRIPTEN_KEEPALIVE
void nextGenerationGenerations(
	uint8_t *const colourGrid,
	uint16_t *const colourTileHistoryGrid,
	uint16_t *const colourTileGrid,
	const int32_t tileY,
	const int32_t tileX,
	const int32_t tileRows,
	const int32_t tileCols,
	uint16_t *const grid,
	uint16_t *const tileGrid,
	const int32_t colourGridWidth,
	uint32_t *shared,
	const uint32_t deadState,
	const uint32_t maxGenState,
	const uint32_t minDeadState,
	const uint32_t width,
	const uint32_t height
) {
	uint32_t bottomY = 0, topY = tileY;
	uint32_t tileRowOffset = 0;

	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;

	const uint32_t tileGridWidth = colourGridWidth >> 8;
	const uint32_t gridWidth = colourGridWidth >> 4;

	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t deadStateVec = wasm_u8x16_splat(deadState);
	const v128_t maxGenStateVec = wasm_u8x16_splat(maxGenState);
	const v128_t minDeadStateVec = wasm_u8x16_splat(minDeadState);
	const v128_t maskVec = wasm_u64x2_splat(0x0102040810204080);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// bounding box
	uint32_t newLeftX = width;
	uint32_t newRightX = 0;
	uint32_t newBottomY = height;
	uint32_t newTopY = 0;

	// population statistics
	uint32_t population = 0;
	uint32_t births = 0;
	uint32_t deaths = 0;

	// find each occupied tile group
	for (int32_t th = 0; th < tileRows; th++) {
		uint32_t leftX = 0;
		const uint32_t colourRowOffset = (th << 4) * colourGridWidth;
		const uint32_t gridRowOffset = (th << 4) * gridWidth;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			uint16_t tiles = tileGrid[tw + tileRowOffset] | colourTileGrid[tw + tileRowOffset];
			uint16_t nextTiles = 0;

			// process each tile in the tile group
			while (tiles) {
				uint32_t b = 31 - __builtin_clz(tiles);
				tiles &= ~(1 << b);

				uint32_t currentX = leftX + xSize * (15 - b);
				uint32_t cx = currentX << 4; // pre-calculated grid offset
				uint32_t tileAlive = 0;

				uint8_t *colourRow = colourGrid + colourRowOffset + cx;
				uint16_t *gridRow = grid + currentX + gridRowOffset;

				// local accumulators prevent loop-carried dependency stalls
				uint32_t tileLeftX = width;
				uint32_t tileRightX = 0;
				uint32_t tileMinY = height;
				uint32_t tileMaxY = 0;

				// process each row of the tile
				uint32_t h = bottomY;
				while (h < topY) {
					uint32_t nextCell = *gridRow;

					v128_t cells = wasm_v8x16_shuffle(
						wasm_u8x16_splat(nextCell >> 8),
						wasm_u8x16_splat(nextCell & 0xff),
						0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23
					);
					cells = wasm_u8x16_gt(wasm_v128_and(cells, maskVec), zeroVec);

					v128_t colourVec = wasm_v128_load(colourRow);
					v128_t origColourVec = wasm_i8x16_eq(colourVec, maxGenStateVec);

					v128_t canBecomeAlive = wasm_v128_or(
						wasm_u8x16_le(colourVec, deadStateVec),
						origColourVec
					);
					v128_t setToAliveMask = wasm_v128_and(cells, canBecomeAlive);

					v128_t biggerThanMinMask = wasm_u8x16_gt(colourVec, minDeadStateVec);

					// optimized fade: Wasm boolean true is 0xFF (-1 in int8).
					// colour + (-1) safely calculates colour - 1 and implicitly handles min clamp.
					v128_t decrementedValues = wasm_i8x16_add(colourVec, biggerThanMinMask);

					v128_t newColourVec = wasm_v128_bitselect(maxGenStateVec, decrementedValues, setToAliveMask);

					// offload demographic logic to fast scalar bitwise operations
					uint32_t m_set = wasm_i8x16_bitmask(setToAliveMask);
					uint32_t m_orig = wasm_i8x16_bitmask(origColourVec);

					population += __builtin_popcount(m_set);
					births += __builtin_popcount(m_set & ~m_orig);
					deaths += __builtin_popcount(m_orig & ~m_set);

					wasm_v128_store(colourRow, newColourVec);
					*gridRow = wasm_i8x16_bitmask(wasm_i8x16_swizzle(setToAliveMask, reverseVec));

					// deduce occupied status purely from integer bits rather than another Vector GT compare
					uint32_t occupiedBits = wasm_i8x16_bitmask(biggerThanMinMask) | m_set;

					if (occupiedBits) {
						tileAlive = 1;
						uint32_t aliveBits = wasm_i8x16_bitmask(wasm_u8x16_gt(newColourVec, deadStateVec));

						if (aliveBits) {
							uint32_t lM = 31 - __builtin_clz(aliveBits);
							uint32_t rM = __builtin_ctz(aliveBits);
							uint32_t rX = cx + rM;
							uint32_t lX = cx + lM;

							// ternary operator forces LLVM to emit branchless `select` instructions
							tileLeftX  = rX < tileLeftX  ? rX : tileLeftX;
							tileRightX = lX > tileRightX ? lX : tileRightX;
							tileMinY   = h  < tileMinY   ? h  : tileMinY;
							tileMaxY   = h  > tileMaxY   ? h  : tileMaxY;
						}
					}

					h++;
					colourRow += colourGridWidth;
					gridRow += gridWidth;
				}

				// apply accumulated tight tile bounds to the global bounding box
				if (tileAlive) {
					nextTiles |= (1 << b);
					newLeftX   = tileLeftX  < newLeftX   ? tileLeftX  : newLeftX;
					newRightX  = tileRightX > newRightX  ? tileRightX : newRightX;
					newBottomY = tileMinY   < newBottomY ? tileMinY   : newBottomY;
					newTopY    = tileMaxY   > newTopY    ? tileMaxY   : newTopY;
				}
			}

			leftX += xSize << 4;
			colourTileGrid[tw + tileRowOffset] = nextTiles;
			colourTileHistoryGrid[tw + tileRowOffset] |= nextTiles;
		}

		bottomY += tileY;
		topY += tileY;
		tileRowOffset += tileGridWidth;
	}

	// ensure the box is not blank
	if (newLeftX >= width) {
		newLeftX = 0;
		newBottomY = 0;
		newRightX = width - 1;
		newTopY = height - 1;
	}

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;
	*shared++ = newLeftX;
	*shared++ = newBottomY;
	*shared++ = newRightX;
	*shared++ = newTopY;
}


// update the life grid region using tiles (body, specialised on whether the tile skip is tracked)
static inline __attribute__((always_inline)) void nextGenerationBody(
	uint16_t *const grid16,
	uint16_t *const nextGrid16,
	const uint32_t gridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	const uint32_t tileGridWidth,
	uint8_t *const indexLookup631,
	uint8_t *const indexLookup632,
	const uint32_t altSpecified,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	const uint32_t width,
	const uint32_t height,
	const uint32_t tileX,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileWidth,
	uint16_t *const blankRow16,
	const int32_t bWidth,
	const int32_t bHeight,
	const int32_t boundedGridType,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	const uint32_t tileGridWholeBytes,
	uint32_t *shared,
	uint8_t *const skipDirty,
	uint32_t *const skipState,
	const uint32_t skipOn
) {
	uint32_t h;
	uint32_t val0, val1, val2;
	uint32_t output;
	uint32_t belowNextTiles, aboveNextTiles;
	uint32_t origValue, tileCells;
	const uint32_t width16 = width >> 4;

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width in 16 bit chunks
	const uint32_t xSize = tileX >> 1;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// flags for edges of tile occupied
	uint32_t neighbours = 0;

	// bottom left
	const uint32_t bLeftX = (width - bWidth + 1) / 2;
	const uint32_t bBottomY = (height - bHeight + 1) / 2;

	// top right
	const uint32_t bRightX = bLeftX + bWidth - 1;
	const uint32_t bTopY = bBottomY + bHeight - 1;

	// grid
	uint16_t *grid = grid16;
	uint16_t *nextGrid = nextGrid16;
	uint16_t *tileGrid = tileGrid16;
	uint16_t *nextTileGrid = nextTileGrid16;
	uint8_t *indexLookup63 = indexLookup631;

	// switch buffers each generation
	if ((counter & 1) != 0) {
		grid = nextGrid16;
		nextGrid = grid16;
		tileGrid = nextTileGrid16;
		nextTileGrid = tileGrid16;

		// get alternate lookup buffer if specified
		if (altSpecified) {
			indexLookup63 = indexLookup632;
		}
	}

	// change-driven tile skip covering still lifes and period 2 oscillators (used when skipState is not 0 and there is no
	// alternate rule)
	// a cell's next state depends only on its Moore neighbourhood; if a tile and the cells next to it are the same in this
	// generation as two generations ago, its next state is the same as in the previous generation, which is exactly what the
	// destination buffer already holds (the buffers alternate), so nothing is written and the tile's bookkeeping is replayed
	// from what was cached two generations ago (same buffer parity)
	// each processed tile compares its new cells with the destination's previous contents (two generations ago) and marks
	// itself, and any neighbour whose shared edge or corner changed, dirty for the next generation
	// skipDirty: 2 * tileRows * tileCols bytes, two maps used alternately by counter parity; each byte has SKIP_PROCESSED set
	// if the tile was processed or skipped in the generation that wrote the map, SKIP_PREV if it was also processed or skipped
	// in the generation before, and SKIP_DIRTY if it or a neighbour changed over two generations
	// skipState: SKIP_HEADER words, then SKIP_LIFE_TILE_WORDS per tile (two sets, one per parity), then
	// SKIP_LIFE_GROUP_WORDS per 16 tile group (two sets)
	// header: [0] expected counter, [1] rule lookup, [4] width, [5] height, [6] kernel, [7] pause << 16 | tracked generations
	// any change to the grid made outside the iterator must set skipState[0] = 0xffffffff (or mark the affected tiles dirty)
	const uint32_t numTiles = tileRows * tileCols;
	const uint32_t tileGridSize = tileGridWholeBytes >> 1;
	const uint8_t *const skipCur = skipDirty + (counter & 1) * numTiles;
	uint8_t *const skipNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	uint32_t *const groupCache = tileCache + SKIP_LIFE_TILE_WORDS * numTiles;
	const uint32_t parity = counter & 1;

	if (skipOn) {
		if (skipState[0] != counter || skipState[1] != (uint32_t)indexLookup631 || skipState[2] != 0 || skipState[3] != 0
			|| skipState[4] != width || skipState[5] != height || skipState[6] != SKIP_KERNEL_LIFE) {
			// not the generation after the last one processed, or the rule or grid changed: process every tile
			memset((uint8_t *)skipCur, SKIP_DIRTY, numTiles);
			memset(groupCache, 0, tileGridSize * SKIP_LIFE_GROUP_WORDS * sizeof(*groupCache));
			skipState[1] = (uint32_t)indexLookup631;
			skipState[2] = 0;
			skipState[3] = 0;
			skipState[4] = width;
			skipState[5] = height;
			skipState[6] = SKIP_KERNEL_LIFE;
		}
		memset(skipNext, 0, numTiles);
	}

	// lane i of a 16 tile group is tile bit 15 - i
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t laneByteVec = wasm_u8x16_make(1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0);
	const v128_t laneBitVec = wasm_u8x16_make(128, 64, 32, 16, 8, 4, 2, 1, 128, 64, 32, 16, 8, 4, 2, 1);
	const v128_t cleanVec = wasm_u8x16_splat(SKIP_PROCESSED | SKIP_PREV);

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridWholeBytes);

	// scan each row of tiles
	for (uint32_t th = 0; th < height >> 4; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the tile row
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = tileRow[tw];
			uint32_t currentX = leftX;

			// the group's tiles that were processed or skipped last generation with no change in or around them
			const uint32_t groupTile = th * tileCols + (tw << 4);
			v128_t tileLaneVec = zeroVec;
			uint32_t groupClean = 0;
			uint32_t *const groupEntry = groupCache + ((th * tileGridWidth + tw) * 2 + parity) * SKIP_GROUP_WORDS;
			if (skipOn && tiles) {
				tileLaneVec = wasm_i8x16_ne(wasm_v128_and(wasm_i8x16_swizzle(wasm_i16x8_splat(tiles), laneByteVec), laneBitVec), zeroVec);
				groupClean = wasm_i8x16_all_true(wasm_v128_or(wasm_i8x16_eq(wasm_v128_load(skipCur + groupTile), cleanVec), wasm_v128_not(tileLaneVec)));
			}

			// group cache (one per parity): [0] valid, [1] tiles, [2] population, [3] rowOccupied, [4] nextTiles,
			// [5] belowNextTiles, [6] aboveNextTiles, [7] spill flags, [8] births | deaths << 16, [9..16] columnOccupied pairs
			if (groupClean && groupEntry[0] && groupEntry[1] == tiles) {
				// no tile in the group can change: replay the group's cached effects
				population += groupEntry[2];
				births += groupEntry[8] & 0xffff;
				deaths += groupEntry[8] >> 16;
				rowOccupied16[th] |= groupEntry[3];
				for (uint32_t k = 0; k < 8; k++) {
					columnOccupied16[(tw << 4) + 2 * k] |= groupEntry[9 + k] & 0xffff;
					columnOccupied16[(tw << 4) + 2 * k + 1] |= groupEntry[9 + k] >> 16;
				}
				nextTileRow[tw] |= groupEntry[4];
				if (th > 0) {
					belowNextTileRow[tw] |= groupEntry[5];
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= groupEntry[6];
				}
				const uint32_t spill = groupEntry[7];
				if (spill) {
					if (spill & 1) nextTileRow[tw - 1] |= 1;
					if (spill & 2) nextTileRow[tw + 1] |= (1 << 15);
					if (spill & 4) belowNextTileRow[tw - 1] |= 1;
					if (spill & 8) belowNextTileRow[tw + 1] |= (1 << 15);
					if (spill & 16) aboveNextTileRow[tw - 1] |= 1;
					if (spill & 32) aboveNextTileRow[tw + 1] |= (1 << 15);
				}

				// the group's tiles were skipped this generation
				wasm_v128_store(skipNext + groupTile, wasm_v128_or(wasm_v128_load(skipNext + groupTile), wasm_v128_and(tileLaneVec, cleanVec)));
			} else if (tiles) {
				// the group's effects are collected locally, applied at the end and (when skipping) cached
				uint32_t nextTiles = 0;
				belowNextTiles = 0;
				aboveNextTiles = 0;
				uint32_t groupRow = 0;
				uint32_t groupSpill = 0;
				uint16_t groupCol[16] = {0};
				const uint32_t groupPopBefore = population;
				const uint32_t groupTiles = tiles;
				const uint32_t groupBirthsBefore = births;
				const uint32_t groupDeathsBefore = deaths;

				uint16_t *gridRow0 = NULL;
				uint16_t *gridRow1 = NULL;
				uint16_t *gridRow2 = NULL;
				uint16_t *nextRow = NULL;

				// compute next generation for each set tile
				while (tiles) {
					uint32_t b = 31 - __builtin_clz(tiles);
					tiles &= ~(1 <<  b);

					leftX = currentX + xSize * (15 - b);

					// mark no cells in this column
					uint32_t colOccupied = 0;

					// mark no cells in the tile rows
					uint32_t rowOccupied = 0;

					// clear the edge flags
					neighbours = 0;

					// tile cache (one per parity): [0] population, [1] colOccupied | rowOccupied << 16,
					// [2] neighbours | any source cells << 16, [3] births | deaths << 16
					const uint32_t skipX = (tw << 4) + (15 - b);
					const uint32_t skipTile = th * tileCols + skipX;
					uint32_t *const tileEntry = tileCache + SKIP_LIFE_TILE_WORDS * skipTile + parity * (SKIP_LIFE_TILE_WORDS >> 1);

					if (skipOn && skipCur[skipTile] == (SKIP_PROCESSED | SKIP_PREV)) {
						// this tile and the cells next to it are the same as two generations ago so its next state is the
						// one the destination already holds: replay the bookkeeping cached two generations ago
						population += tileEntry[0];
						births += tileEntry[3] & 0xffff;
						deaths += tileEntry[3] >> 16;
						colOccupied = tileEntry[1] & 0xffff;
						rowOccupied = tileEntry[1] >> 16;
						neighbours = tileEntry[2] & 0xffff;
						tileCells = tileEntry[2] >> 16;
						skipNext[skipTile] |= SKIP_PROCESSED | SKIP_PREV;
					} else {
						// cells in this tile that differ from two generations ago (the destination's previous contents)
						uint32_t changed = 0;
						const uint32_t popBefore = population;
						const uint32_t birthsBefore = births;
						const uint32_t deathsBefore = deaths;
						const uint32_t oldFirstRow = nextGrid[bottomY * gridWidth + leftX];
						const uint32_t oldLastRow = nextGrid[(topY - 1) * gridWidth + leftX];

						// process the bottom row of the tile
						h = bottomY;
						uint32_t rowIndex = 32768;

						// current row
						gridRow1 = grid + h * gridWidth + leftX;

						// deal with bottom row of the grid
						if (h == 0) {
							gridRow0 = blankRow16;
						} else {
							gridRow0 = gridRow1 - gridWidth;
						}

						// next row
						gridRow2 = gridRow1 + gridWidth;

						// row in destination grid
						nextRow = nextGrid + h * gridWidth + leftX;

						// get original value (used for top row only and then to determine if any cells were alive in tile)
						origValue = *gridRow1;

						// mix of original cells and cells computed in this tile
						tileCells = origValue;

						// check if at left edge of grid
						if (!leftX) {
							// process left edge tile first row
							val0 = (*gridRow0 << 1) | (*(gridRow0 + 1) >> 15);
							val1 = (origValue << 1) | (*(gridRow1 + 1) >> 15);
							val2 = (*gridRow2 << 1) | (*(gridRow2 + 1) >> 15);
							output = val0 | val1 | val2;
							if (output) {
								// get first 4 bits
								output = indexLookup63[(val0 >> 12) | (val1 >> 12) << 6 | (val2 & 258048)] << 12;

								// add three sets of 4 bits
								output |= indexLookup63[((val0 >> 8) & 63) | ((val1 >> 2) & 4032) | ((val2 << 4) & 258048)] << 8;
								output |= indexLookup63[((val0 >> 4) & 63) | ((val1 << 2) & 4032) | ((val2 << 8) & 258048)] << 4;
								output |= indexLookup63[(val0 & 63) | (val1 & 63) << 6 | (val2 & 63) << 12];

								// check if any cells are set
								if (output) {
									// update row and column occupied flags
									colOccupied |= output;
									rowOccupied |= rowIndex;

									// check for right column now set
									if (output & 1) {
										neighbours |= bottomRightSet;
									}

									// bottom row set
									neighbours |= bottomSet;

									// update population
									population += __builtin_popcount(output);
								}
							}

							// save output 16bits
							changed |= output ^ *nextRow;
							*nextRow = output;
							nextRow += gridWidth;

							// update statistics
							if (output | origValue) {
								births += __builtin_popcount(output & ~origValue);
								deaths += __builtin_popcount(origValue & ~output);
							}

							// process left edge tile middle rows
							h++;
							rowIndex >>= 1;
							while (h < topY - 1) {
								// get original value for next row
								origValue = *gridRow2;
								tileCells |= origValue;

								// next row
								gridRow2 += gridWidth;

								// read three rows
								val0 = val1;
								val1 = val2;
								val2 = (*gridRow2 << 1) | (*(gridRow2 + 1) >> 15);
								output = val0 | val1 | val2;
								if (output) {
									// get first 4 bits
									output = indexLookup63[(val0 >> 12) | (val1 >> 12) << 6 | (val2 & 258048)] << 12;

									// add three sets of 4 bits
									output |= indexLookup63[((val0 >> 8) & 63) | ((val1 >> 2) & 4032) | ((val2 << 4) & 258048)] << 8;
									output |= indexLookup63[((val0 >> 4) & 63) | ((val1 << 2) & 4032) | ((val2 << 8) & 258048)] << 4;
									output |= indexLookup63[(val0 & 63) | (val1 & 63) << 6 | (val2 & 63) << 12];

									// check if any cells are set
									if (output) {
										// update row and column occupied flags
										colOccupied |= output;
										rowOccupied |= rowIndex;

										// update population
										population += __builtin_popcount(output);
									}
								}

								// save output 16bits
								changed |= output ^ *nextRow;
								*nextRow = output;
								nextRow += gridWidth;

								// update statistics
								if (output | origValue) {
									births += __builtin_popcount(output & ~origValue);
									deaths += __builtin_popcount(origValue & ~output);
								}

								// next row
								h++;
								rowIndex >>= 1;
							}

							// process left edge last row
							origValue = *gridRow2;
							tileCells |= origValue;

							// deal with top row
							if (h == height - 1) {
								gridRow2 = blankRow16;
							} else {
								gridRow2 += gridWidth;
							}

							// read three rows
							val0 = val1;
							val1 = val2;
							val2 = (*gridRow2 << 1) | (*(gridRow2 + 1) >> 15);
							output = val0 | val1 | val2;
							if (output) {
								// get first 4 bits
								output = indexLookup63[(val0 >> 12) | (val1 >> 12) << 6 | (val2 & 258048)] << 12;

								// get next 4 bits
								output |= indexLookup63[((val0 >> 8) & 63) | ((val1 >> 2) & 4032) | ((val2 << 4) & 258048)] << 8;
								output |= indexLookup63[((val0 >> 4) & 63) | ((val1 << 2) & 4032) | ((val2 << 8) & 258048)] << 4;
								output |= indexLookup63[(val0 & 63) | (val1 & 63) << 6 | (val2 & 63) << 12];

								// check if any cells are set
								if (output) {
									// update row and column occupied flags
									colOccupied |= output;
									rowOccupied |= rowIndex;

									// update population
									population += __builtin_popcount(output);

									// check for right column now set
									if (output & 1) {
										neighbours |= topRightSet;
									}

									// top row set
									neighbours |= topSet;
								}
							}

							// save output 16bits
							changed |= output ^ *nextRow;
							*nextRow = output;
							nextRow += gridWidth;

							// update statistics
							if (output | origValue) {
								births += __builtin_popcount(output & ~origValue);
								deaths += __builtin_popcount(origValue & ~output);
							}
						} else {
							// check if at right edge
							if (leftX >= width16 - 1) {
								// process right edge tile first row
								val0 = ((*(gridRow0 - 1) & 1) << 17) | (*gridRow0 << 1);
								val1 = ((*(gridRow1 - 1) & 1) << 17) | (origValue << 1);
								val2 = ((*(gridRow2 - 1) & 1) << 17) | (*gridRow2 << 1);
								output = val0 | val1 | val2;
								if (output) {
									// get first 4 bits
									output = indexLookup63[(val0 >> 12) | (val1 >> 12) << 6 | (val2 & 258048)] << 12;

									// add three sets of 4 bits
									output |= indexLookup63[((val0 >> 8) & 63) | ((val1 >> 2) & 4032) | ((val2 << 4) & 258048)] << 8;
									output |= indexLookup63[((val0 >> 4) & 63) | ((val1 << 2) & 4032) | ((val2 << 8) & 258048)] << 4;
									output |= indexLookup63[(val0 & 63) | (val1 & 63) << 6 | (val2 & 63) << 12];

									// check if any cells are set
									if (output) {
										// update row and column occupied flags
										colOccupied |= output;
										rowOccupied |= rowIndex;

										// update population
										population += __builtin_popcount(output);

										// check for left column now set
										if (output & 32768) {
											neighbours |= bottomLeftSet;
										}

										// bottom row set
										neighbours |= bottomSet;
									}
								}

								// save output 16bits
								changed |= output ^ *nextRow;
								*nextRow = output;
								nextRow += gridWidth;

								// update statistics
								if (output | origValue) {
									births += __builtin_popcount(output & ~origValue);
									deaths += __builtin_popcount(origValue & ~output);
								}

								// process left edge tile middle rows
								h++;
								rowIndex >>= 1;

								while (h < topY - 1) {
									// get original value for next row
									origValue = *gridRow2;
									tileCells |= origValue;

									// next row
									gridRow2 += gridWidth;

									// read three rows
									val0 = val1;
									val1 = val2;
									val2 = ((*(gridRow2 - 1) & 1) << 17) | (*gridRow2 << 1);
									output = val0 | val1 | val2;
									if (output) {
										// get first 4 bits
										output = indexLookup63[(val0 >> 12) | (val1 >> 12) << 6 | (val2 & 258048)] << 12;

										// add three sets of 4 bits
										output |= indexLookup63[((val0 >> 8) & 63) | ((val1 >> 2) & 4032) | ((val2 << 4) & 258048)] << 8;
										output |= indexLookup63[((val0 >> 4) & 63) | ((val1 << 2) & 4032) | ((val2 << 8) & 258048)] << 4;
										output |= indexLookup63[(val0 & 63) | (val1 & 63) << 6 | (val2 & 63) << 12];

										// check if any cells are set
										if (output) {
											// update row and column occupied flags
											colOccupied |= output;
											rowOccupied |= rowIndex;

											// update population
											population += __builtin_popcount(output);
										}
									}

									// save output 16bits
									changed |= output ^ *nextRow;
									*nextRow = output;
									nextRow += gridWidth;

									// update statistics
									if (output | origValue) {
										births += __builtin_popcount(output & ~origValue);
										deaths += __builtin_popcount(origValue & ~output);
									}

									// next row
									h++;
									rowIndex >>= 1;
								}

								// process left edge last row
								origValue = *gridRow2;
								tileCells |= origValue;

								// deal with top row
								if (h == height - 1) {
									gridRow2 = blankRow16;
								} else {
									gridRow2 += gridWidth;
								}

								// read three rows
								val0 = val1;
								val1 = val2;
								val2 = ((*(gridRow2 - 1) & 1) << 17) | (*gridRow2 << 1);
								output = val0 | val1 | val2;
								if (output) {
									// get first 4 bits
									output = indexLookup63[(val0 >> 12) | (val1 >> 12) << 6 | (val2 & 258048)] << 12;

									// get next 4 bits
									output |= indexLookup63[((val0 >> 8) & 63) | ((val1 >> 2) & 4032) | ((val2 << 4) & 258048)] << 8;
									output |= indexLookup63[((val0 >> 4) & 63) | ((val1 << 2) & 4032) | ((val2 << 8) & 258048)] << 4;
									output |= indexLookup63[(val0 & 63) | (val1 & 63) << 6 | (val2 & 63) << 12];

									// check if any cells are set
									if (output) {
										// update row and column occupied flags
										colOccupied |= output;
										rowOccupied |= rowIndex;

										// update population
										population += __builtin_popcount(output);

										// check for left column now set
										if (output & 32768) {
											neighbours |= topLeftSet;
										}

										// top row set
										neighbours |= topSet;
									}
								}

								// save output 16bits
								changed |= output ^ *nextRow;
								*nextRow = output;
								nextRow += gridWidth;

								// update statistics
								if (output | origValue) {
									births += __builtin_popcount(output & ~origValue);
									deaths += __builtin_popcount(origValue & ~output);
								}
							} else {
								// process normal tile
								val0 = ((*(gridRow0 - 1) & 1) << 17) | (*gridRow0 << 1) | (*(gridRow0 + 1) >> 15);
								val1 = ((*(gridRow1 - 1) & 1) << 17) | (origValue << 1) | (*(gridRow1 + 1) >> 15);
								val2 = ((*(gridRow2 - 1) & 1) << 17) | (*gridRow2 << 1) | (*(gridRow2 + 1) >> 15);
								output = val0 | val1 | val2;
								if (output) {
									// get first 4 bits
									output = indexLookup63[(val0 >> 12) | (val1 >> 12) << 6 | (val2 & 258048)] << 12;

									// add three sets of 4 bits
									output |= indexLookup63[((val0 >> 8) & 63) | ((val1 >> 2) & 4032) | ((val2 << 4) & 258048)] << 8;
									output |= indexLookup63[((val0 >> 4) & 63) | ((val1 << 2) & 4032) | ((val2 << 8) & 258048)] << 4;
									output |= indexLookup63[(val0 & 63) | (val1 & 63) << 6 | (val2 & 63) << 12];

									// check if any cells are set
									if (output) {
										// update row and column occupied flags
										colOccupied |= output;
										rowOccupied |= rowIndex;

										// update population
										population += __builtin_popcount(output);

										// check for left column now set
										if (output & 32768) {
											neighbours |= bottomLeftSet;
										}

										// check for right column now set
										if (output & 1) {
											neighbours |= bottomRightSet;
										}

										// bottom row set
										neighbours |= bottomSet;
									}
								}

								// save output 16bits
								changed |= output ^ *nextRow;
								*nextRow = output;
								nextRow += gridWidth;

								// update statistics
								if (output | origValue) {
									births += __builtin_popcount(output & ~origValue);
									deaths += __builtin_popcount(origValue & ~output);
								}

								// process middle rows of the tile
								h++;
								rowIndex >>= 1;

								while (h < topY - 1) {
									// get original value for next row
									origValue = *gridRow2;
									tileCells |= origValue;

									// next row
									gridRow2 += gridWidth;

									// read three rows
									val0 = val1;
									val1 = val2;
									val2 = ((*(gridRow2 - 1) & 1) << 17) | (*gridRow2 << 1) | (*(gridRow2 + 1) >> 15);
									output = val0 | val1 | val2;
									if (output) {
										// get first 4 bits
										output = indexLookup63[(val0 >> 12) | (val1 >> 12) << 6 | (val2 & 258048)] << 12;

										// get next 4 bits
										output |= indexLookup63[((val0 >> 8) & 63) | ((val1 >> 2) & 4032) | ((val2 << 4) & 258048)] << 8;
										output |= indexLookup63[((val0 >> 4) & 63) | ((val1 << 2) & 4032) | ((val2 << 8) & 258048)] << 4;
										output |= indexLookup63[(val0 & 63) | (val1 & 63) << 6 | (val2 & 63) << 12];

										// check if any cells are set
										if (output) {
											// update row and column occupied flags
											colOccupied |= output;
											rowOccupied |= rowIndex;

											// update population
											population += __builtin_popcount(output);
										}
									}

									// save output 16bits
									changed |= output ^ *nextRow;
									*nextRow = output;
									nextRow += gridWidth;

									// update statistics
									if (output | origValue) {
										births += __builtin_popcount(output & ~origValue);
										deaths += __builtin_popcount(origValue & ~output);
									}

									// next row
									h++;
									rowIndex >>= 1;
								}

								// get original value
								origValue = *gridRow2;
								tileCells |= origValue;

								// deal with top row
								if (h == height - 1) {
									gridRow2 = blankRow16;
								} else {
									gridRow2 += gridWidth;
								}

								// read three rows
								val0 = val1;
								val1 = val2;
								val2 = ((*(gridRow2 - 1) & 1) << 17) | (*gridRow2 << 1) | (*(gridRow2 + 1) >> 15);
								output = val0 | val1 | val2;
								if (output) {
									// get first 4 bits
									output = indexLookup63[(val0 >> 12) | (val1 >> 12) << 6 | (val2 & 258048)] << 12;

									// get next 4 bits
									output |= indexLookup63[((val0 >> 8) & 63) | ((val1 >> 2) & 4032) | ((val2 << 4) & 258048)] << 8;
									output |= indexLookup63[((val0 >> 4) & 63) | ((val1 << 2) & 4032) | ((val2 << 8) & 258048)] << 4;
									output |= indexLookup63[(val0 & 63) | (val1 & 63) << 6 | (val2 & 63) << 12];

									// check if any cells are set
									if (output) {
										// update row and column occupied flag
										colOccupied |= output;
										rowOccupied |= rowIndex;

										// update population
										population += __builtin_popcount(output);

										// check for left column now set
										if (output & 32768) {
											neighbours |= topLeftSet;
										}

										// check for right column now set
										if (output & 1) {
											neighbours |= topRightSet;
										}

										// top row set
										neighbours |= topSet;
									}
								}

								// save output 16bits
								changed |= output ^ *nextRow;
								*nextRow = output;
								nextRow += gridWidth;

								// update statistics
								if (output | origValue) {
									births += __builtin_popcount(output & ~origValue);
									deaths += __builtin_popcount(origValue & ~output);
								}
							}
						}

						if (skipOn) {
							// save the bookkeeping for when the tile is skipped
							tileEntry[0] = population - popBefore;
							tileEntry[1] = colOccupied | (rowOccupied << 16);
							tileEntry[2] = neighbours | ((tileCells != 0) << 16);
							tileEntry[3] = (births - birthsBefore) | ((deaths - deathsBefore) << 16);

							// processed this generation, and whether it was processed or skipped in the previous one
							const uint32_t prevFlag = SKIP_PROCESSED | ((skipCur[skipTile] & SKIP_PROCESSED) ? SKIP_PREV : 0);

							if (changed) {
								// mark this tile, and each neighbouring tile whose neighbourhood includes a changed cell, to be processed
								// next generation (bit 15 is the left column, bit 0 the right; the first row is the bottom one)
								const uint32_t firstRowChg = nextGrid[bottomY * gridWidth + leftX] ^ oldFirstRow;
								const uint32_t lastRowChg = nextGrid[(topY - 1) * gridWidth + leftX] ^ oldLastRow;
								const uint32_t hasLeft = (skipX > 0), hasRight = (skipX < tileCols - 1);
								const uint32_t hasBelow = (th > 0), hasAbove = (th < tileRows - 1);
								skipNext[skipTile] |= prevFlag | SKIP_DIRTY;
								if ((changed & 32768) && hasLeft) skipNext[skipTile - 1] |= SKIP_DIRTY;
								if ((changed & 1) && hasRight) skipNext[skipTile + 1] |= SKIP_DIRTY;
								if (firstRowChg && hasBelow) skipNext[skipTile - tileCols] |= SKIP_DIRTY;
								if (lastRowChg && hasAbove) skipNext[skipTile + tileCols] |= SKIP_DIRTY;
								if ((firstRowChg & 32768) && hasBelow && hasLeft) skipNext[skipTile - tileCols - 1] |= SKIP_DIRTY;
								if ((firstRowChg & 1) && hasBelow && hasRight) skipNext[skipTile - tileCols + 1] |= SKIP_DIRTY;
								if ((lastRowChg & 32768) && hasAbove && hasLeft) skipNext[skipTile + tileCols - 1] |= SKIP_DIRTY;
								if ((lastRowChg & 1) && hasAbove && hasRight) skipNext[skipTile + tileCols + 1] |= SKIP_DIRTY;
							} else {
								skipNext[skipTile] |= prevFlag;
							}
						}
					}

					// check which columns contained cells
					if (colOccupied) {
						// check for left column set
						if (colOccupied & 32768) {
							neighbours |= leftSet;
						}

						// check for right column set
						if (colOccupied & 1) {
							neighbours |= rightSet;
						}
					}

					// save the column occupied cells
					groupCol[15 - b] = colOccupied;

					// check if the source or output were alive
					if (colOccupied || tileCells) {
						// update
						nextTiles |= (1 << b);

						// check for neighbours
						if (neighbours) {
							// check whether left edge occupied
							if (neighbours & leftSet) {
								if (b < 15) {
									nextTiles |= (1 << (b + 1));
								} else {
									// set in previous set if not at left edge
									if ((tw > 0) && (leftX > 0)) {
										groupSpill |= 1;
									}
								}
							}

							// check whether right edge occupied
							if (neighbours & rightSet) {
								if (b > 0) {
									nextTiles |= (1 << (b - 1));
								} else {
									// set carry over to go into next set if not at right edge
									if ((tw < tileCols16 - 1) && (leftX < width16 - 1)) {
										groupSpill |= 2;
									}
								}
							}

							// check whether bottom edge occupied
							if (neighbours & bottomSet) {
								// set in lower tile set
								belowNextTiles |= (1 << b);
							}

							// check whether top edge occupied
							if (neighbours & topSet) {
								// set in upper tile set
								aboveNextTiles |= (1 << b);
							}

							// check whether bottom left occupied
							if (neighbours & bottomLeftSet) {
								if (b < 15) {
									belowNextTiles |= (1 << (b + 1));
								} else {
									if ((tw > 0) && (leftX > 0)) {
										groupSpill |= 4;
									}
								}
							}

							// check whether bottom right occupied
							if (neighbours & bottomRightSet) {
								if (b > 0) {
									belowNextTiles |= (1 << (b - 1));
								} else {
									if ((tw < tileCols16 - 1) && (leftX < width16 - 1)) {
										groupSpill |= 8;
									}
								}
							}

							// check whether top left occupied
							if (neighbours & topLeftSet) {
								if (b < 15) {
									aboveNextTiles |= (1 << (b + 1));
								} else {
									if ((tw > 0) && (leftX > 0)) {
										groupSpill |= 16;
									}
								}
							}

							// check whether top right occupied
							if (neighbours & topRightSet) {
								if (b > 0) {
									aboveNextTiles |= (1 << (b - 1));
								} else {
									if ((tw < tileCols16 - 1) && (leftX < width16 - 1)) {
										groupSpill |= 32;
									}
								}
							}
						}
					}

					// save the row occupied falgs
					groupRow |= rowOccupied;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}

				// apply the occupancy and the tiles set in the neighbouring groups
				rowOccupied16[th] |= groupRow;
				for (uint32_t k = 0; k < 16; k++) {
					columnOccupied16[(tw << 4) + k] |= groupCol[k];
				}
				if (groupSpill) {
					if (groupSpill & 1) nextTileRow[tw - 1] |= 1;
					if (groupSpill & 2) nextTileRow[tw + 1] |= (1 << 15);
					if (groupSpill & 4) belowNextTileRow[tw - 1] |= 1;
					if (groupSpill & 8) belowNextTileRow[tw + 1] |= (1 << 15);
					if (groupSpill & 16) aboveNextTileRow[tw - 1] |= 1;
					if (groupSpill & 32) aboveNextTileRow[tw + 1] |= (1 << 15);
				}

				// cache the group's effects for when every tile in it is skipped
				if (skipOn) {
					groupEntry[0] = 1;
					groupEntry[1] = groupTiles;
					groupEntry[2] = population - groupPopBefore;
					groupEntry[3] = groupRow;
					groupEntry[4] = nextTiles;
					groupEntry[5] = belowNextTiles;
					groupEntry[6] = aboveNextTiles;
					groupEntry[7] = groupSpill;
					groupEntry[8] = (births - groupBirthsBefore) | ((deaths - groupDeathsBefore) << 16);
					for (uint32_t k = 0; k < 8; k++) {
						groupEntry[9 + k] = groupCol[2 * k] | ((uint32_t)groupCol[2 * k + 1] << 16);
					}
				}
			}

			// next tile set
			leftX = currentX + (xSize << 4);
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// remove bounded grid column and row entries (+1 in all directions)
	if (boundedGridType != -1) {
		if (bWidth != 0) {
			columnOccupied16[(bLeftX - 1) >> 4] &= ~(1 << (~(bLeftX - 1) & 15));
			columnOccupied16[(bRightX + 1) >> 4] &= ~(1 << (~(bRightX + 1) & 15));
			columnOccupied16[(bLeftX - 2) >> 4] &= ~(1 << (~(bLeftX - 2) & 15));
			columnOccupied16[(bRightX + 2) >> 4] &= ~(1 << (~(bRightX + 2) & 15));
		}
		if (bHeight != 0) {
			rowOccupied16[(bBottomY - 1) >> 4] &= ~(1 << (~(bBottomY - 1) & 15));
			rowOccupied16[(bTopY + 1) >> 4] &= ~(1 << (~(bTopY + 1) & 15));
			rowOccupied16[(bBottomY - 2) >> 4] &= ~(1 << (~(bBottomY - 2) & 15));
			rowOccupied16[(bTopY + 2) >> 4] &= ~(1 << (~(bTopY + 2) & 15));
		}
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileWidth * sizeof(*blankTileRow));

	// the next call continues from this generation
	if (skipOn) {
		skipState[0] = counter + 1;
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}

EMSCRIPTEN_KEEPALIVE
// update the life grid region using tiles
// the tile skip is used when skipState is not 0 and no alternate rule is specified; it pauses itself for SKIP_LIFE_PAUSE
// generations when fewer than 1 in SKIP_LIFE_MIN_CLEAN processed tiles could be skipped, since then tracking costs more than
// it saves (busy patterns), and then tries again
void nextGeneration(

	uint16_t *const grid16,
	uint16_t *const nextGrid16,
	const uint32_t gridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	const uint32_t tileGridWidth,
	uint8_t *const indexLookup631,
	uint8_t *const indexLookup632,
	const uint32_t altSpecified,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	const uint32_t width,
	const uint32_t height,
	const uint32_t tileX,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileWidth,
	uint16_t *const blankRow16,
	const int32_t bWidth,
	const int32_t bHeight,
	const int32_t boundedGridType,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	const uint32_t tileGridWholeBytes,
	uint32_t *shared,
	uint8_t *const skipDirty,
	uint32_t *const skipState
) {
	if (skipState == 0 || altSpecified) {
		nextGenerationBody(grid16, nextGrid16, gridWidth, tileGrid16, nextTileGrid16, tileGridWidth, indexLookup631, indexLookup632, altSpecified, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, tileX, ySize, tileRows, tileCols, blankTileRow, blankTileWidth, blankRow16, bWidth, bHeight, boundedGridType, counter, bottomRightSet, bottomSet, topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, tileGridWholeBytes, shared, skipDirty, skipState, 0);
		return;
	}

	// skip state from the previous generation (any mismatch means the grid or rule changed)
	const uint32_t numTiles = tileRows * tileCols;
	const uint32_t valid = skipState[0] == counter && skipState[1] == (uint32_t)indexLookup631 && skipState[4] == width
		&& skipState[5] == height && skipState[6] == SKIP_KERNEL_LIFE;
	const uint32_t mode = valid ? skipState[7] : 0;
	const uint32_t pause = mode >> 16;
	uint32_t tracked = mode & 0xffff;

	if (pause) {
		// paused: run without tracking, and start again from scratch when the pause ends
		nextGenerationBody(grid16, nextGrid16, gridWidth, tileGrid16, nextTileGrid16, tileGridWidth, indexLookup631, indexLookup632, altSpecified, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, tileX, ySize, tileRows, tileCols, blankTileRow, blankTileWidth, blankRow16, bWidth, bHeight, boundedGridType, counter, bottomRightSet, bottomSet, topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, tileGridWholeBytes, shared, skipDirty, skipState, 0);
		skipState[0] = (pause > 1) ? counter + 1 : 0xffffffff;
		skipState[7] = (pause - 1) << 16;
		return;
	}

	// track (the body processes every tile if the state is not valid)
	nextGenerationBody(grid16, nextGrid16, gridWidth, tileGrid16, nextTileGrid16, tileGridWidth, indexLookup631, indexLookup632, altSpecified, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, tileX, ySize, tileRows, tileCols, blankTileRow, blankTileWidth, blankRow16, bWidth, bHeight, boundedGridType, counter, bottomRightSet, bottomSet, topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, tileGridWholeBytes, shared, skipDirty, skipState, 1);
	if (!valid) {
		tracked = 0;
	}
	if (tracked < 0xffff) {
		tracked++;
	}

	// once tracking has settled (two generations are needed to compare with), check how many tiles can be skipped next
	if (tracked >= 3) {
		const uint8_t *const skipNext = skipDirty + (((counter & 1) ^ 1) * numTiles);
		const v128_t processedVec = wasm_u8x16_splat(SKIP_PROCESSED);
		const v128_t cleanVec = wasm_u8x16_splat(SKIP_PROCESSED | SKIP_PREV);
		uint32_t processed = 0, clean = 0;
		for (uint32_t i = 0; i < numTiles; i += 16) {
			const v128_t v = wasm_v128_load(skipNext + i);
			processed += __builtin_popcount(wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_and(v, processedVec), wasm_u8x16_splat(0))));
			clean += __builtin_popcount(wasm_i8x16_bitmask(wasm_i8x16_eq(v, cleanVec)));
		}
		if (clean * SKIP_LIFE_MIN_CLEAN < processed) {
			skipState[7] = SKIP_LIFE_PAUSE << 16;
			return;
		}
	}
	skipState[7] = tracked;
}



EMSCRIPTEN_KEEPALIVE
// compute super rule next generation (after state 0 and 1) for Moore neighbourhood
void nextGenerationSuperMoore(
	uint16_t *const grid16,
	uint16_t *const nextGrid16,
	const uint32_t gridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileGrid,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	uint8_t *const colourGrid8,
	uint8_t *const nextColourGrid8,
	const uint32_t colourGridWidth,
	uint16_t *const columnOccupied16,
	uint16_t *const columnAliveOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	uint16_t *const rowAliveOccupied16,
	const uint32_t rowOccupiedWidth,
	const uint32_t width,
	const uint32_t height,
	const uint32_t tileX,
	const uint32_t ySize,
	const uint32_t tileCols,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	uint32_t population,
	uint32_t births,
	uint32_t deaths,
	uint32_t *shared,
	uint8_t *const memoIn,
	uint8_t *const memoOut,
	uint32_t *const memoState,
	uint16_t *const memoBits
) {
	uint32_t c, e, value;
	uint32_t ccol, rcol;
	int32_t calc;

	// constants
	const uint32_t aliveWith14 = (1 << 1) | (1 << 3) | (1 << 5) | (1 << 7) | (1 << 9) | (1 << 11) | (1 << 13) | (1 << 14) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);
	const uint32_t aliveWith14or18 = aliveWith14 | (1 << 18);
	const uint32_t alive1or3or5or7 = (1 << 1) | (1 << 3) | (1 << 5) | (1 << 7);
	const uint32_t alive9to25 = (1 << 9) | (1 << 11) | (1 << 13) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);
	const uint32_t alive1or3or5or9or11 = (1 << 1) | (1 << 3) | (1 << 5) | (1 << 9) | (1 << 11);
	const uint32_t alive7or13or15or17or19or21or23or25 = (1 << 7) | (1 << 13) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);
	const uint32_t alive1or5or7or9or11 = (1 << 1) | (1 << 5) | (1 << 7) | (1 << 9) | (1 << 11);
	const uint32_t alive13or15or17or19or21or23or25 = (1 << 13) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);
	const uint32_t alive9or11 = (1 << 9) | (1 << 11);
	const uint32_t alive1or3or5or13or15or17or19or21or23or25 = (1 << 1) | (1 << 3) | (1 << 5) | (1 << 13) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);

	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;

	// explicitly separate the read and write buffers
	uint16_t *restrict grid = grid16;
	uint16_t *tileGrid = tileGrid16;
	uint8_t *restrict colourGrid = nextColourGrid8;
	uint8_t *restrict outputGrid = colourGrid8;

	if (counter & 1) {
		grid = nextGrid16;
		tileGrid = nextTileGrid16;
		colourGrid = colourGrid8;
		outputGrid = nextColourGrid8;
	}

	// unchanged neighbourhood reuse
	// memoIn and memoOut are private copies (same layout as the colour grid) of the colour input and output of each tile the last
	// time it was processed, and memoBits holds the 16 bit Life row each segment received and what it was changed to
	// memoState holds a header followed by two words per tile: a stamp, and the number of segments reused last generation
	// shifted left one with bit 0 set if the copies need updating
	// a segment's previous output is only reused if its colour neighbourhood (rows above and below and the cells either side,
	// including the corners) and its incoming Life row are identical to last time
	// tiles on the edge of the grid always use the full computation (the original reads past the neighbourhood there)
	// header: [0] expected counter, [1] kernel, [2] memoBits, [4] width, [5] height
	const uint32_t memoEnabled = (memoState != 0);
	const uint32_t memoTileRows = height >> 4;
	const uint32_t numTiles = memoTileRows * tileCols;
	uint32_t *const memoTile = memoState + 8;
	const uint32_t memoWant = counter + 1;
	const uint32_t memoStaleBit = 0x80000000;
	const uint32_t memoSegsPerRow = width >> 4;
	const v128_t memoZeroVec = wasm_u8x16_splat(0);
	const v128_t memoReverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	if (memoEnabled) {
		// invalidate everything if this is not the generation after the last one processed or the grid changed
		if (memoState[0] != counter || memoState[1] != 31 || memoState[2] != (uint32_t)memoBits || memoState[4] != width || memoState[5] != height) {
			memset(memoTile, 0, numTiles * 2 * sizeof(*memoTile));
			memoState[1] = 31;
			memoState[2] = (uint32_t)memoBits;
			memoState[4] = width;
			memoState[5] = height;
		}
	}

	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
	memset(columnAliveOccupied16, 0, columnOccupiedWidth * sizeof(*columnAliveOccupied16));
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
	memset(rowAliveOccupied16, 0, rowOccupiedWidth * sizeof(*rowAliveOccupied16));

	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < height >> 4; th++) {
		uint32_t leftX = 0;

		uint16_t *tileGridRow = tileGrid + th * tileGridWidth;
		uint16_t *colourTileRow = colourTileGrid + th * tileGridWidth;
		uint16_t *colourTileHistoryRow = colourTileHistoryGrid + th * tileGridWidth;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			uint32_t tiles = tileGridRow[tw] | colourTileRow[tw];
			uint32_t currentX = leftX;
			uint32_t origTiles = tiles;

			while (tiles) {
				uint32_t b = 31 - __builtin_clz(tiles);
				tiles &= ~(1 << b);

				leftX = currentX + xSize * (15 - b);

				uint32_t colOccupied = 0;
				uint32_t colAliveOccupied = 0;
				uint32_t rowOccupied = 0;
				uint32_t rowAliveOccupied = 0;
				uint32_t rowIndex = 32768;
				uint32_t typeMask = 0;

				// check whether this tile and its neighbours have valid copies from the previous generation
				// a neighbour without a valid copy was not processed in the previous generation so was empty
				// a neighbour processed last generation without updating its copies is marked stale so the tile can't be checked
				const uint32_t memoCr = leftX << 4;
				const uint32_t tileIndex = th * tileCols + leftX;
				const uint32_t hasWest = (leftX > 0);
				const uint32_t hasEast = (memoCr + 16 < width);
				const uint32_t hasBelow = (th > 0);
				const uint32_t hasAbove = (th < memoTileRows - 1);
				const uint32_t memoInterior = hasWest && hasEast && hasBelow && hasAbove;
				uint32_t memoOK = 0, belowOK = 0, aboveOK = 0, leftOK = 0, rightOK = 0, belowLeftOK = 0, belowRightOK = 0, aboveLeftOK = 0, aboveRightOK = 0;
				if (memoEnabled && memoInterior) {
					const uint32_t memoStale = memoWant | memoStaleBit;
					const uint32_t belowStamp = memoTile[(tileIndex - tileCols) << 1];
					const uint32_t aboveStamp = memoTile[(tileIndex + tileCols) << 1];
					const uint32_t leftStamp = memoTile[(tileIndex - 1) << 1];
					const uint32_t rightStamp = memoTile[(tileIndex + 1) << 1];
					const uint32_t belowLeftStamp = memoTile[(tileIndex - tileCols - 1) << 1];
					const uint32_t belowRightStamp = memoTile[(tileIndex - tileCols + 1) << 1];
					const uint32_t aboveLeftStamp = memoTile[(tileIndex + tileCols - 1) << 1];
					const uint32_t aboveRightStamp = memoTile[(tileIndex + tileCols + 1) << 1];

					// only look for reuse in tiles that had some last generation, re-checking busy tiles every 8 generations
					memoOK = memoTile[tileIndex << 1] == memoWant && ((memoTile[(tileIndex << 1) + 1] >> 1) || (counter & 7) == 0)
						&& belowStamp != memoStale && aboveStamp != memoStale && leftStamp != memoStale && rightStamp != memoStale
						&& belowLeftStamp != memoStale && belowRightStamp != memoStale && aboveLeftStamp != memoStale && aboveRightStamp != memoStale;
					belowOK = memoOK && belowStamp == memoWant;
					aboveOK = memoOK && aboveStamp == memoWant;
					leftOK = memoOK && leftStamp == memoWant;
					rightOK = memoOK && rightStamp == memoWant;
					belowLeftOK = memoOK && belowLeftStamp == memoWant;
					belowRightOK = memoOK && belowRightStamp == memoWant;
					aboveLeftOK = memoOK && aboveLeftStamp == memoWant;
					aboveRightOK = memoOK && aboveRightStamp == memoWant;
				}
				uint32_t memoHits = 0;

				for (uint32_t h = bottomY; h < topY; h++) {
					uint32_t cr = (leftX << 4);

					uint16_t *restrict gridRow = grid + h * gridWidth + leftX;
					const uint8_t *restrict colourGridRow = colourGrid + h * colourGridWidth + cr;
					const uint8_t *restrict aboveRow = (h == 0) ? blankColourRow : (colourGridRow - colourGridWidth);
					const uint8_t *restrict belowRow = (h == height - 1) ? blankColourRow : (colourGridRow + colourGridWidth);

					uint8_t *restrict destRow = outputGrid + h * colourGridWidth + cr;

					// check whether this segment can be reused or skipped
					// done is 1 if the previous output was reused, 2 if the segment was empty, 0 if it must be computed
					uint32_t memoDone = 0;
					uint8_t *const memoDestRow = destRow;
					const uint32_t memoBitIn = *gridRow;
					const uint32_t memoSeg = h * memoSegsPerRow + leftX;
					const uint32_t memoRow = h - bottomY;

					if (memoInterior) {
						const uint8_t *mRow1 = colourGrid + h * colourGridWidth + memoCr;
						const uint8_t *mRow0 = mRow1 - colourGridWidth;
						const uint8_t *mRow2 = mRow1 + colourGridWidth;
						const v128_t origCellsVec = wasm_v128_load(mRow1);
						const v128_t aboveCellsVec = wasm_v128_load(mRow0);
						const v128_t belowCellsVec = wasm_v128_load(mRow2);
						const uint32_t westCell = mRow1[-1], eastCell = mRow1[16];
						const uint32_t aboveWestCell = mRow0[-1], aboveEastCell = mRow0[16];
						const uint32_t belowWestCell = mRow2[-1], belowEastCell = mRow2[16];

						if (memoOK && memoBits[memoSeg << 1] == memoBitIn) {
							const uint8_t *memoInRow = memoIn + h * colourGridWidth + memoCr;
							const uint32_t r = memoRow;
							const v128_t prevAboveVec = (r > 0 || belowOK) ? wasm_v128_load(memoInRow - colourGridWidth) : memoZeroVec;
							const v128_t prevBelowVec = (r < 15 || aboveOK) ? wasm_v128_load(memoInRow + colourGridWidth) : memoZeroVec;
							const v128_t prevCellsVec = wasm_v128_load(memoInRow);
							const uint32_t prevWest = leftOK ? memoInRow[-1] : 0;
							const uint32_t prevEast = rightOK ? memoInRow[16] : 0;
							const uint32_t prevAboveWest = ((r > 0) ? leftOK : belowLeftOK) ? memoInRow[-(int32_t)colourGridWidth - 1] : 0;
							const uint32_t prevAboveEast = ((r > 0) ? rightOK : belowRightOK) ? memoInRow[-(int32_t)colourGridWidth + 16] : 0;
							const uint32_t prevBelowWest = ((r < 15) ? leftOK : aboveLeftOK) ? memoInRow[colourGridWidth - 1] : 0;
							const uint32_t prevBelowEast = ((r < 15) ? rightOK : aboveRightOK) ? memoInRow[colourGridWidth + 16] : 0;

							const v128_t sameVec = wasm_v128_and(wasm_v128_and(wasm_i8x16_eq(aboveCellsVec, prevAboveVec), wasm_i8x16_eq(origCellsVec, prevCellsVec)), wasm_i8x16_eq(belowCellsVec, prevBelowVec));
							if (wasm_i8x16_all_true(sameVec) && westCell == prevWest && eastCell == prevEast
								&& aboveWestCell == prevAboveWest && aboveEastCell == prevAboveEast && belowWestCell == prevBelowWest && belowEastCell == prevBelowEast) {
								// neighbourhood and Life row unchanged so the result is the same as last time
								const v128_t outVec = wasm_v128_load(memoOut + h * colourGridWidth + memoCr);
								wasm_v128_store(memoDestRow, outVec);

								// replay any cells the Life row had cleared: odd states were deaths, state 6 removed births
								const uint32_t memoBitOut = memoBits[(memoSeg << 1) + 1];
								if (memoBitOut != memoBitIn) {
									*gridRow = memoBitOut;
									const uint32_t cleared = memoBitIn & ~memoBitOut;
									const uint32_t oddCells = wasm_i8x16_bitmask(wasm_i8x16_swizzle(wasm_i8x16_shl(origCellsVec, 7), memoReverseVec));
									deaths += __builtin_popcount(cleared & oddCells);
									births -= __builtin_popcount(cleared & ~oddCells);
									population -= __builtin_popcount(cleared);
								}

								// update occupancy (bit 15 is the leftmost cell)
								const uint32_t occupied = wasm_i8x16_bitmask(wasm_i8x16_swizzle(wasm_u8x16_gt(outVec, memoZeroVec), memoReverseVec));
								if (occupied) {
									colOccupied |= occupied;
									rowOccupied |= rowIndex;
									const uint32_t aliveCells = wasm_i8x16_bitmask(wasm_i8x16_swizzle(wasm_i8x16_shl(outVec, 7), memoReverseVec));
									if (aliveCells) {
										colAliveOccupied |= aliveCells;
										rowAliveOccupied |= rowIndex;
									}
								}

								memoDone = 1;
								memoHits++;
							}
						}

						// an empty neighbourhood with no Life cells stays empty
						if (!memoDone && memoBitIn == 0 && !(westCell | eastCell | aboveWestCell | aboveEastCell | belowWestCell | belowEastCell)
							&& !wasm_v128_any_true(wasm_v128_or(wasm_v128_or(aboveCellsVec, origCellsVec), belowCellsVec))) {
							wasm_v128_store(memoDestRow, memoZeroVec);
							memoDone = 2;
						}
					}

					if (!memoDone) {

						uint32_t lcol = 0;
						if (cr == 0) {
							c = 0;
							ccol = 0;
						} else {
							c = *(colourGridRow - 1);
							ccol = (1 << *(aboveRow - 1)) | (1 << c) | (1 << *(belowRow - 1));
						}
						e = *colourGridRow;
						rcol = (1 << e) | (1 << *belowRow) | (1 << *aboveRow);

						uint32_t nextCell = *gridRow;

						// keep track of modifications purely in this scalar register
						uint32_t modifiedCell = nextCell;

						uint32_t colIndex = 1 << 15;
						while (colIndex > 0) {
							colourGridRow++;
							belowRow++;
							aboveRow++;

							c = e;
							e = *colourGridRow;
							lcol = ccol;
							ccol = rcol;
							rcol = (1 << e) | (1 << *belowRow) | (1 << *aboveRow);
							value = c;

							typeMask = lcol | ccol | rcol;
							bool process = true;

							if (typeMask & (1 << 6)) {
								process = false;
								switch (c) {
									case 1:  value = 2; break;
									case 3:
									case 5:  value = 4; break;
									case 7:
									case 8:  value = 0; break;
									case 9:  value = 10; break;
									case 11: value = 12; break;
									default:
										if (c >= 13) value = 0;
										else process = true;
										break;
								}

								// clear cell locally if necessary
								if (!process && (modifiedCell & colIndex)) {
									modifiedCell &= ~colIndex;
									if (c & 1) {
										deaths++;
									} else {
										// just born in a cell that state 6 keeps dead
										births--;
									}
									population--;
								}
							}

							if (process) {
								// use the active memory state (modifiedCell) for logical checks
								if (modifiedCell & colIndex) {
									if ((c & 1) == 0) {
										switch (c) {
											case 4:
												value = 3;
												break;
											case 6:
												modifiedCell &= ~colIndex;
												births--;
												population--;
												break;
											case 8:
												value = 7;
												break;
											default:
												value = 1;
												calc = typeMask & alive9to25;

												if (((typeMask & alive1or3or5or7) == 0) && (__builtin_popcount(calc) == 1)) {
													value = 31 - __builtin_clz(calc);
												} else {
													calc = typeMask & alive13or15or17or19or21or23or25;
													if ((typeMask & (1 << 3)) && ((typeMask & alive1or5or7or9or11) == 0) && (__builtin_popcount(calc) == 1)) {
														value = 31 - __builtin_clz(calc);
													} else {
														calc = typeMask & alive9or11;
														if ((typeMask & (1 << 7)) && ((typeMask & alive1or3or5or13or15or17or19or21or23or25) == 0) && (__builtin_popcount(calc) == 1)) {
															value = 31 - __builtin_clz(calc);
														} else {
															calc = typeMask & alive7or13or15or17or19or21or23or25;
															if (calc && ((typeMask & alive1or3or5or9or11) == 0)) {
																value = 13;
															}
														}
													}
												}
												break;
										}
									}
								} else {
									if (c & 1) {
										if (c <= 11) {
											value = (c == 5) ? 4 : (c + 1);
										} else {
											value = 0;
										}
									} else {
										if (c >= 14) {
											switch (c) {
												case 14: value = 0; break;
												case 16: if (typeMask & aliveWith14) value = 14; break;
												case 18: if (typeMask & (1 << 22)) value = 22; break;
												case 20: if (typeMask & (1 << 18)) value = 18; break;
												case 22: if (typeMask & (1 << 20)) value = 20; break;
												case 24: if (typeMask & aliveWith14or18) value = 18; break;
											}
										}
									}
								}
							}

							*destRow++ = value;

							if (value > 0) {
								colOccupied |= colIndex;
								rowOccupied |= rowIndex;

								if (value & 1) {
									colAliveOccupied |= colIndex;
									rowAliveOccupied |= rowIndex;
								}
							}

							colIndex >>= 1;
						}

						// commit modifications to RAM only if bits changed
						if (modifiedCell != nextCell) {
							*gridRow = modifiedCell;
						}

					}

					// record the output and Life row for this segment
					if (memoEnabled && memoDone != 1) {
						wasm_v128_store(memoOut + h * colourGridWidth + memoCr, wasm_v128_load(memoDestRow));
						memoBits[memoSeg << 1] = memoBitIn;
						memoBits[(memoSeg << 1) + 1] = *gridRow;
					}

					rowIndex >>= 1;
				}

				// save the number of segments reused and flag whether this tile's copies need updating at the end of the generation
				// (they can't be updated now since neighbouring tiles still need the previous generation's copies)
				// edge tiles are never checked but always keep their copies up to date for their neighbours
				if (memoEnabled) {
					memoTile[(tileIndex << 1) + 1] = memoInterior ? ((memoHits << 1) | (memoHits != 16)) : ((16 << 1) | 1);
				}

				columnOccupied16[leftX] |= colOccupied;
				rowOccupied16[th] |= rowOccupied;
				columnAliveOccupied16[leftX] |= colAliveOccupied;
				rowAliveOccupied16[th] |= rowAliveOccupied;
			}

			colourTileRow[tw] = origTiles;
			colourTileHistoryRow[tw] |= origTiles;
			leftX = currentX + (xSize << 4);
		}

		bottomY += ySize;
		topY += ySize;
	}

	// update the private copies for the tiles processed this generation
	if (memoEnabled) {
		const uint32_t memoStamp = counter + 2;

		for (uint32_t th = 0; th < memoTileRows; th++) {
			const uint16_t *processedRow = colourTileGrid + th * tileGridWidth;

			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t tiles = processedRow[tw];

				while (tiles) {
					const uint32_t bit = 31 - __builtin_clz(tiles);
					tiles &= ~(1 << bit);

					const uint32_t tileX16 = (tw << 4) + (15 - bit);
					const uint32_t tileIndex = th * tileCols + tileX16;
					const uint32_t flags = memoTile[(tileIndex << 1) + 1];
					uint32_t stamp = memoStamp;

					// tiles with no reuse only update their copies on the generation before they are re-checked
					if ((flags >> 1) == 0 && (counter & 7) != 7) {
						stamp |= memoStaleBit;
					} else if (flags & 1) {
						const uint32_t offset = (th << 4) * colourGridWidth + (tileX16 << 4);
						const uint8_t *src = colourGrid + offset;
						uint8_t *mIn = memoIn + offset;

						for (uint32_t y = 0; y < 16; y++) {
							wasm_v128_store(mIn, wasm_v128_load(src));
							src += colourGridWidth;
							mIn += colourGridWidth;
						}
					}

					memoTile[tileIndex << 1] = stamp;
				}
			}
		}

		memoState[0] = counter + 1;
	}

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
	shared = updateBoundingBox(columnAliveOccupied16, columnOccupiedWidth, rowAliveOccupied16, rowOccupiedWidth, width, height, shared);
}


EMSCRIPTEN_KEEPALIVE
// compute super rule next generation (after state 0 and 1) for Hex neighbourhood
void nextGenerationSuperHex(
	uint16_t *const grid16,
	uint16_t *const nextGrid16,
	const uint32_t gridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileGrid,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	uint8_t *const colourGrid8,
	uint8_t *const nextColourGrid8,
	const uint32_t colourGridWidth,
	uint16_t *const columnOccupied16,
	uint16_t *const columnAliveOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	uint16_t *const rowAliveOccupied16,
	const uint32_t rowOccupiedWidth,
	const uint32_t width,
	const uint32_t height,
	const uint32_t tileX,
	const uint32_t ySize,
	const uint32_t tileCols,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	uint32_t population,
	uint32_t births,
	uint32_t deaths,
	uint32_t *shared,
	uint8_t *const memoIn,
	uint8_t *const memoOut,
	uint32_t *const memoState,
	uint16_t *const memoBits
) {
	uint32_t nw, n, w, c, e, se, s;
	int32_t calc;

	// constants
	const uint32_t aliveWith14 = (1 << 1) | (1 << 3) | (1 << 5) | (1 << 7) | (1 << 9) | (1 << 11) | (1 << 13) | (1 << 14) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);
	const uint32_t aliveWith14or18 = aliveWith14 | (1 << 18);
	const uint32_t alive1or3or5or7 = (1 << 1) | (1 << 3) | (1 << 5) | (1 << 7);
	const uint32_t alive9to25 = (1 << 9) | (1 << 11) | (1 << 13) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);
	const uint32_t alive1or3or5or9or11 = (1 << 1) | (1 << 3) | (1 << 5) | (1 << 9) | (1 << 11);
	const uint32_t alive7or13or15or17or19or21or23or25 = (1 << 7) | (1 << 13) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);
	const uint32_t alive1or5or7or9or11 = (1 << 1) | (1 << 5) | (1 << 7) | (1 << 9) | (1 << 11);
	const uint32_t alive13or15or17or19or21or23or25 = (1 << 13) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);
	const uint32_t alive9or11 = (1 << 9) | (1 << 11);
	const uint32_t alive1or3or5or13or15or17or19or21or23or25 = (1 << 1) | (1 << 3) | (1 << 5) | (1 << 13) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);

	// tile width in 16 bit chunks
	const uint32_t xSize = tileX >> 1;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// grid
	uint16_t *grid = grid16;
	uint16_t *tileGrid = tileGrid16;
	uint8_t *colourGrid = nextColourGrid8;
	uint8_t *outputGrid = colourGrid8;

	// select the correct grid
	if (counter & 1) {
		grid = nextGrid16;
		tileGrid = nextTileGrid16;
		colourGrid = colourGrid8;
		outputGrid = nextColourGrid8;
	}

	// unchanged neighbourhood reuse
	// memoIn and memoOut are private copies (same layout as the colour grid) of the colour input and output of each tile the last
	// time it was processed, and memoBits holds the 16 bit Life row each segment received and what it was changed to
	// memoState holds a header followed by two words per tile: a stamp, and the number of segments reused last generation
	// shifted left one with bit 0 set if the copies need updating
	// a segment's previous output is only reused if its colour neighbourhood (rows above and below and the cells either side,
	// including the corners) and its incoming Life row are identical to last time
	// tiles on the edge of the grid always use the full computation (the original reads past the neighbourhood there)
	// header: [0] expected counter, [1] kernel, [2] memoBits, [4] width, [5] height
	const uint32_t memoEnabled = (memoState != 0);
	const uint32_t memoTileRows = height >> 4;
	const uint32_t numTiles = memoTileRows * tileCols;
	uint32_t *const memoTile = memoState + 8;
	const uint32_t memoWant = counter + 1;
	const uint32_t memoStaleBit = 0x80000000;
	const uint32_t memoSegsPerRow = width >> 4;
	const v128_t memoZeroVec = wasm_u8x16_splat(0);
	const v128_t memoReverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	if (memoEnabled) {
		// invalidate everything if this is not the generation after the last one processed or the grid changed
		if (memoState[0] != counter || memoState[1] != 33 || memoState[2] != (uint32_t)memoBits || memoState[4] != width || memoState[5] != height) {
			memset(memoTile, 0, numTiles * 2 * sizeof(*memoTile));
			memoState[1] = 33;
			memoState[2] = (uint32_t)memoBits;
			memoState[4] = width;
			memoState[5] = height;
		}
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
	memset(columnAliveOccupied16, 0, columnOccupiedWidth * sizeof(*columnAliveOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
	memset(rowAliveOccupied16, 0, rowOccupiedWidth * sizeof(*rowAliveOccupied16));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < height >> 4; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the tile row and colour tile rows
		uint16_t *tileGridRow = tileGrid + th * tileGridWidth;
		uint16_t *colourTileRow = colourTileGrid + th * tileGridWidth;
		uint16_t *colourTileHistoryRow = colourTileHistoryGrid + th * tileGridWidth;

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = tileGridRow[tw] | colourTileRow[tw];
			uint32_t currentX = leftX;
			uint32_t origTiles = tiles;

			// compute next colour for each tile in the set
			while (tiles) {
				uint32_t b = 31 - __builtin_clz(tiles);
				tiles &= ~(1 << b);

				leftX = currentX + xSize * (15 - b);

				// mark no cells in this column
				uint32_t colOccupied = 0;
				uint32_t colAliveOccupied = 0;

				// mark no cells in the tile rows
				uint32_t rowOccupied = 0;
				uint32_t rowAliveOccupied = 0;
				uint32_t rowIndex = 32768;

				// clear type mask
				uint32_t typeMask = 0;

				// check whether this tile and its neighbours have valid copies from the previous generation
				// a neighbour without a valid copy was not processed in the previous generation so was empty
				// a neighbour processed last generation without updating its copies is marked stale so the tile can't be checked
				const uint32_t memoCr = leftX << 4;
				const uint32_t tileIndex = th * tileCols + leftX;
				const uint32_t hasWest = (leftX > 0);
				const uint32_t hasEast = (memoCr + 16 < width);
				const uint32_t hasBelow = (th > 0);
				const uint32_t hasAbove = (th < memoTileRows - 1);
				const uint32_t memoInterior = hasWest && hasEast && hasBelow && hasAbove;
				uint32_t memoOK = 0, belowOK = 0, aboveOK = 0, leftOK = 0, rightOK = 0, belowLeftOK = 0, belowRightOK = 0, aboveLeftOK = 0, aboveRightOK = 0;
				if (memoEnabled && memoInterior) {
					const uint32_t memoStale = memoWant | memoStaleBit;
					const uint32_t belowStamp = memoTile[(tileIndex - tileCols) << 1];
					const uint32_t aboveStamp = memoTile[(tileIndex + tileCols) << 1];
					const uint32_t leftStamp = memoTile[(tileIndex - 1) << 1];
					const uint32_t rightStamp = memoTile[(tileIndex + 1) << 1];
					const uint32_t belowLeftStamp = memoTile[(tileIndex - tileCols - 1) << 1];
					const uint32_t belowRightStamp = memoTile[(tileIndex - tileCols + 1) << 1];
					const uint32_t aboveLeftStamp = memoTile[(tileIndex + tileCols - 1) << 1];
					const uint32_t aboveRightStamp = memoTile[(tileIndex + tileCols + 1) << 1];

					// only look for reuse in tiles that had some last generation, re-checking busy tiles every 8 generations
					memoOK = memoTile[tileIndex << 1] == memoWant && ((memoTile[(tileIndex << 1) + 1] >> 1) || (counter & 7) == 0)
						&& belowStamp != memoStale && aboveStamp != memoStale && leftStamp != memoStale && rightStamp != memoStale
						&& belowLeftStamp != memoStale && belowRightStamp != memoStale && aboveLeftStamp != memoStale && aboveRightStamp != memoStale;
					belowOK = memoOK && belowStamp == memoWant;
					aboveOK = memoOK && aboveStamp == memoWant;
					leftOK = memoOK && leftStamp == memoWant;
					rightOK = memoOK && rightStamp == memoWant;
					belowLeftOK = memoOK && belowLeftStamp == memoWant;
					belowRightOK = memoOK && belowRightStamp == memoWant;
					aboveLeftOK = memoOK && aboveLeftStamp == memoWant;
					aboveRightOK = memoOK && aboveRightStamp == memoWant;
				}
				uint32_t memoHits = 0;

				// process each row
				for (uint32_t h = bottomY; h < topY; h++) {
					// get correct starting colour index
					uint32_t cr = (leftX << 4);

					// get the grid and colour grid row
					uint16_t *gridRow = grid + h * gridWidth + leftX;
					uint8_t *colourGridRow = colourGrid + h * colourGridWidth + cr;
					uint8_t *aboveRow = colourGridRow - colourGridWidth;
					uint8_t *belowRow = colourGridRow + colourGridWidth;

					// deal with bottom row of the grid
					if (h == 0) {
						aboveRow = blankColourRow;
					}
					if (h == height - 1) {
						belowRow = blankColourRow;
					}

					// destination to write bit cells
					uint8_t *destRow = outputGrid + h * colourGridWidth + cr;

					// check whether this segment can be reused or skipped
					// done is 1 if the previous output was reused, 2 if the segment was empty, 0 if it must be computed
					uint32_t memoDone = 0;
					uint8_t *const memoDestRow = destRow;
					const uint32_t memoBitIn = *gridRow;
					const uint32_t memoSeg = h * memoSegsPerRow + leftX;
					const uint32_t memoRow = h - bottomY;

					if (memoInterior) {
						const uint8_t *mRow1 = colourGrid + h * colourGridWidth + memoCr;
						const uint8_t *mRow0 = mRow1 - colourGridWidth;
						const uint8_t *mRow2 = mRow1 + colourGridWidth;
						const v128_t origCellsVec = wasm_v128_load(mRow1);
						const v128_t aboveCellsVec = wasm_v128_load(mRow0);
						const v128_t belowCellsVec = wasm_v128_load(mRow2);
						const uint32_t westCell = mRow1[-1], eastCell = mRow1[16];
						const uint32_t aboveWestCell = mRow0[-1], aboveEastCell = mRow0[16];
						const uint32_t belowWestCell = mRow2[-1], belowEastCell = mRow2[16];

						if (memoOK && memoBits[memoSeg << 1] == memoBitIn) {
							const uint8_t *memoInRow = memoIn + h * colourGridWidth + memoCr;
							const uint32_t r = memoRow;
							const v128_t prevAboveVec = (r > 0 || belowOK) ? wasm_v128_load(memoInRow - colourGridWidth) : memoZeroVec;
							const v128_t prevBelowVec = (r < 15 || aboveOK) ? wasm_v128_load(memoInRow + colourGridWidth) : memoZeroVec;
							const v128_t prevCellsVec = wasm_v128_load(memoInRow);
							const uint32_t prevWest = leftOK ? memoInRow[-1] : 0;
							const uint32_t prevEast = rightOK ? memoInRow[16] : 0;
							const uint32_t prevAboveWest = ((r > 0) ? leftOK : belowLeftOK) ? memoInRow[-(int32_t)colourGridWidth - 1] : 0;
							const uint32_t prevAboveEast = ((r > 0) ? rightOK : belowRightOK) ? memoInRow[-(int32_t)colourGridWidth + 16] : 0;
							const uint32_t prevBelowWest = ((r < 15) ? leftOK : aboveLeftOK) ? memoInRow[colourGridWidth - 1] : 0;
							const uint32_t prevBelowEast = ((r < 15) ? rightOK : aboveRightOK) ? memoInRow[colourGridWidth + 16] : 0;

							const v128_t sameVec = wasm_v128_and(wasm_v128_and(wasm_i8x16_eq(aboveCellsVec, prevAboveVec), wasm_i8x16_eq(origCellsVec, prevCellsVec)), wasm_i8x16_eq(belowCellsVec, prevBelowVec));
							if (wasm_i8x16_all_true(sameVec) && westCell == prevWest && eastCell == prevEast
								&& aboveWestCell == prevAboveWest && aboveEastCell == prevAboveEast && belowWestCell == prevBelowWest && belowEastCell == prevBelowEast) {
								// neighbourhood and Life row unchanged so the result is the same as last time
								const v128_t outVec = wasm_v128_load(memoOut + h * colourGridWidth + memoCr);
								wasm_v128_store(memoDestRow, outVec);

								// replay any cells the Life row had cleared: odd states were deaths, state 6 removed births
								const uint32_t memoBitOut = memoBits[(memoSeg << 1) + 1];
								if (memoBitOut != memoBitIn) {
									*gridRow = memoBitOut;
									const uint32_t cleared = memoBitIn & ~memoBitOut;
									const uint32_t oddCells = wasm_i8x16_bitmask(wasm_i8x16_swizzle(wasm_i8x16_shl(origCellsVec, 7), memoReverseVec));
									deaths += __builtin_popcount(cleared & oddCells);
									births -= __builtin_popcount(cleared & ~oddCells);
									population -= __builtin_popcount(cleared);
								}

								// update occupancy (bit 15 is the leftmost cell)
								const uint32_t occupied = wasm_i8x16_bitmask(wasm_i8x16_swizzle(wasm_u8x16_gt(outVec, memoZeroVec), memoReverseVec));
								if (occupied) {
									colOccupied |= occupied;
									rowOccupied |= rowIndex;
									const uint32_t aliveCells = wasm_i8x16_bitmask(wasm_i8x16_swizzle(wasm_i8x16_shl(outVec, 7), memoReverseVec));
									if (aliveCells) {
										colAliveOccupied |= aliveCells;
										rowAliveOccupied |= rowIndex;
									}
								}

								memoDone = 1;
								memoHits++;
							}
						}

						// an empty neighbourhood with no Life cells stays empty
						if (!memoDone && memoBitIn == 0 && !(westCell | eastCell | aboveWestCell | aboveEastCell | belowWestCell | belowEastCell)
							&& !wasm_v128_any_true(wasm_v128_or(wasm_v128_or(aboveCellsVec, origCellsVec), belowCellsVec))) {
							wasm_v128_store(memoDestRow, memoZeroVec);
							memoDone = 2;
						}
					}

					if (!memoDone) {

						// get initial neighbours
						if (cr == 0) {
							c = 0;
							n = 0;
						} else {
							c = *(colourGridRow - 1);
							n = *(aboveRow - 1);
						}
						se = *belowRow;
						e = *colourGridRow;

						// process each 16bit chunk (16 cells) along the row
						uint32_t nextCell = *gridRow;

						// process each cell in the chunk
						uint32_t colIndex = 1 << 15;
						while (colIndex > 0) {
							// shift neighbourhood left
							nw = n;
							n = *aboveRow;
							w = c;
							c = e;
							e = *(colourGridRow + 1);
							s = se;
							se = *(belowRow + 1);
							uint32_t value = c;

							// typemask has a bit set per state in the neighbouring cells
							typeMask = (1 << nw) | (1 << n) | (1 << e) | (1 << w) | (1 << s) | (1 << se);

							// handle state 6
							bool process = true;

							if (typeMask & (1 << 6)) {
								process = false;

								if (c == 1) {
									value = 2;
								} else if (c == 3 || c == 5) {
									value = 4;
								} else if (c == 7 || c == 8 || c >= 13) {
									value = 0;
								} else if (c == 9) {
									value = 10;
								} else if (c == 11) {
									value = 12;
								} else {
									process = true;
								}

								// clear cell in bit grid
								if (!process && (nextCell & colIndex)) {
									*gridRow &= ~colIndex;
									if (c & 1) {
										deaths++;
									} else {
										// just born in a cell that state 6 keeps dead
										births--;
									}
									population--;
								}
							}

							// check whether state still needs processing
							if (process) {
								// get cell state from bit grid
								if (nextCell & colIndex) {
									// cell alive
									// was cell alive in this generation
									if ((c & 1) == 0) {
										// cell was dead so has been born now
										switch (c) {
											case 4:
												value = 3;
												break;

											case 6:
												// clear cell in bit grid
												*gridRow &= ~colIndex;
												births--;
												population--;
												break;

											case 8:
												value = 7;
												break;

											default:
												value = 1;
												calc = typeMask & alive9to25;

												if (((typeMask & alive1or3or5or7) == 0) && (__builtin_popcount(calc) == 1)) {
													// the bit index gives the cell state
													value = 31 - __builtin_clz(calc);
												} else {
													calc = typeMask & alive13or15or17or19or21or23or25;
													if ((typeMask & (1 << 3)) && ((typeMask & alive1or5or7or9or11) == 0) && (__builtin_popcount(calc) == 1)) {
														value = 31 - __builtin_clz(calc);
													} else {
														calc = typeMask & alive9or11;
														if ((typeMask & (1 << 7)) && ((typeMask & alive1or3or5or13or15or17or19or21or23or25) == 0) && (__builtin_popcount(calc) == 1)) {
															value = 31 - __builtin_clz(calc);
														} else {
															calc = typeMask & alive7or13or15or17or19or21or23or25;
															if (calc && ((typeMask & alive1or3or5or9or11) == 0)) {
																value = 13;
															}
														}
													}
												}
												break;
										}
									}
								} else {
									// cell dead
									// was cell alive in this generation
									if (c & 1) {
										// cell was alive so has died
										if (c <= 11) {
											if (c == 5) {
												value = 4;
											} else {
												value = c + 1;
											}
										} else {
											value = 0;
										}
									} else {
										// cell is still dead
										if (c >= 14) {
											switch (c) {
												case 14:
													value = 0;
													break;

												case 16:
													if (typeMask & aliveWith14) {
														value = 14;
													}
													break;

												case 18:
													if (typeMask & (1 << 22)) {
														value = 22;
													}
													break;

												case 20:
													if (typeMask & (1 << 18)) {
														value = 18;
													}
													break;

												case 22:
													if (typeMask & (1 << 20)) {
														value = 20;
													}
													break;

												case 24:
													if (typeMask & aliveWith14or18) {
														value = 18;
													}
													break;
											}
										}
									}
								}
							}

							// output new cell state
							*destRow = value;
							destRow++;

							if (value > 0) {
								colOccupied |= colIndex;
								rowOccupied |= rowIndex;

								// update alive tracker
								if (value & 1) {
									colAliveOccupied |= colIndex;
									rowAliveOccupied |= rowIndex;
								}
							}

							// next bit cell
							colIndex >>= 1;

							// get next column
							colourGridRow++;
							belowRow++;
							aboveRow++;
						}

						// next row
					}

					// record the output and Life row for this segment
					if (memoEnabled && memoDone != 1) {
						wasm_v128_store(memoOut + h * colourGridWidth + memoCr, wasm_v128_load(memoDestRow));
						memoBits[memoSeg << 1] = memoBitIn;
						memoBits[(memoSeg << 1) + 1] = *gridRow;
					}

					rowIndex >>= 1;
				}

				// save the number of segments reused and flag whether this tile's copies need updating at the end of the generation
				// (they can't be updated now since neighbouring tiles still need the previous generation's copies)
				// edge tiles are never checked but always keep their copies up to date for their neighbours
				if (memoEnabled) {
					memoTile[(tileIndex << 1) + 1] = memoInterior ? ((memoHits << 1) | (memoHits != 16)) : ((16 << 1) | 1);
				}

				columnOccupied16[leftX] |= colOccupied;
				rowOccupied16[th] |= rowOccupied;
				columnAliveOccupied16[leftX] |= colAliveOccupied;
				rowAliveOccupied16[th] |= rowAliveOccupied;
			}

			// save the tile group
			colourTileRow[tw] = origTiles;
			colourTileHistoryRow[tw] |= origTiles;

			// next tile set
			leftX = currentX + (xSize << 4);
		}

		// next tile row
		bottomY += ySize;
		topY += ySize;
	}

	// return data to JS
	// update the private copies for the tiles processed this generation
	if (memoEnabled) {
		const uint32_t memoStamp = counter + 2;

		for (uint32_t th = 0; th < memoTileRows; th++) {
			const uint16_t *processedRow = colourTileGrid + th * tileGridWidth;

			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t tiles = processedRow[tw];

				while (tiles) {
					const uint32_t bit = 31 - __builtin_clz(tiles);
					tiles &= ~(1 << bit);

					const uint32_t tileX16 = (tw << 4) + (15 - bit);
					const uint32_t tileIndex = th * tileCols + tileX16;
					const uint32_t flags = memoTile[(tileIndex << 1) + 1];
					uint32_t stamp = memoStamp;

					// tiles with no reuse only update their copies on the generation before they are re-checked
					if ((flags >> 1) == 0 && (counter & 7) != 7) {
						stamp |= memoStaleBit;
					} else if (flags & 1) {
						const uint32_t offset = (th << 4) * colourGridWidth + (tileX16 << 4);
						const uint8_t *src = colourGrid + offset;
						uint8_t *mIn = memoIn + offset;

						for (uint32_t y = 0; y < 16; y++) {
							wasm_v128_store(mIn, wasm_v128_load(src));
							src += colourGridWidth;
							mIn += colourGridWidth;
						}
					}

					memoTile[tileIndex << 1] = stamp;
				}
			}
		}

		memoState[0] = counter + 1;
	}

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding boxes
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
	shared = updateBoundingBox(columnAliveOccupied16, columnOccupiedWidth, rowAliveOccupied16, rowOccupiedWidth, width, height, shared);
}


EMSCRIPTEN_KEEPALIVE
// compute super rule next generation (after state 0 and 1) for von Neumann neighbourhood
void nextGenerationSuperVN(
	uint16_t *const grid16,
	uint16_t *const nextGrid16,
	const uint32_t gridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileGrid,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	uint8_t *const colourGrid8,
	uint8_t *const nextColourGrid8,
	const uint32_t colourGridWidth,
	uint16_t *const columnOccupied16,
	uint16_t *const columnAliveOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	uint16_t *const rowAliveOccupied16,
	const uint32_t rowOccupiedWidth,
	const uint32_t width,
	const uint32_t height,
	const uint32_t tileX,
	const uint32_t ySize,
	const uint32_t tileCols,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	uint32_t population,
	uint32_t births,
	uint32_t deaths,
	uint32_t *shared,
	uint8_t *const memoIn,
	uint8_t *const memoOut,
	uint32_t *const memoState,
	uint16_t *const memoBits
) {
	uint32_t  n, w, c, e, s;
	int32_t calc;

	// constants
	const uint32_t aliveWith14 = (1 << 1) | (1 << 3) | (1 << 5) | (1 << 7) | (1 << 9) | (1 << 11) | (1 << 13) | (1 << 14) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);
	const uint32_t aliveWith14or18 = aliveWith14 | (1 << 18);
	const uint32_t alive1or3or5or7 = (1 << 1) | (1 << 3) | (1 << 5) | (1 << 7);
	const uint32_t alive9to25 = (1 << 9) | (1 << 11) | (1 << 13) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);
	const uint32_t alive1or3or5or9or11 = (1 << 1) | (1 << 3) | (1 << 5) | (1 << 9) | (1 << 11);
	const uint32_t alive7or13or15or17or19or21or23or25 = (1 << 7) | (1 << 13) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);
	const uint32_t alive1or5or7or9or11 = (1 << 1) | (1 << 5) | (1 << 7) | (1 << 9) | (1 << 11);
	const uint32_t alive13or15or17or19or21or23or25 = (1 << 13) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);
	const uint32_t alive9or11 = (1 << 9) | (1 << 11);
	const uint32_t alive1or3or5or13or15or17or19or21or23or25 = (1 << 1) | (1 << 3) | (1 << 5) | (1 << 13) | (1 << 15) | (1 << 17) | (1 << 19) | (1 << 21) | (1 << 23) | (1 << 25);

	// tile width in 16 bit chunks
	const uint32_t xSize = tileX >> 1;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// grid
	uint16_t *grid = grid16;
	uint16_t *tileGrid = tileGrid16;
	uint8_t *colourGrid = nextColourGrid8;
	uint8_t *outputGrid = colourGrid8;

	// select the correct grid
	if (counter & 1) {
		grid = nextGrid16;
		tileGrid = nextTileGrid16;
		colourGrid = colourGrid8;
		outputGrid = nextColourGrid8;
	}

	// unchanged neighbourhood reuse
	// memoIn and memoOut are private copies (same layout as the colour grid) of the colour input and output of each tile the last
	// time it was processed, and memoBits holds the 16 bit Life row each segment received and what it was changed to
	// memoState holds a header followed by two words per tile: a stamp, and the number of segments reused last generation
	// shifted left one with bit 0 set if the copies need updating
	// a segment's previous output is only reused if its colour neighbourhood (rows above and below and the cells either side,
	// including the corners) and its incoming Life row are identical to last time
	// tiles on the edge of the grid always use the full computation (the original reads past the neighbourhood there)
	// header: [0] expected counter, [1] kernel, [2] memoBits, [4] width, [5] height
	const uint32_t memoEnabled = (memoState != 0);
	const uint32_t memoTileRows = height >> 4;
	const uint32_t numTiles = memoTileRows * tileCols;
	uint32_t *const memoTile = memoState + 8;
	const uint32_t memoWant = counter + 1;
	const uint32_t memoStaleBit = 0x80000000;
	const uint32_t memoSegsPerRow = width >> 4;
	const v128_t memoZeroVec = wasm_u8x16_splat(0);
	const v128_t memoReverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	if (memoEnabled) {
		// invalidate everything if this is not the generation after the last one processed or the grid changed
		if (memoState[0] != counter || memoState[1] != 32 || memoState[2] != (uint32_t)memoBits || memoState[4] != width || memoState[5] != height) {
			memset(memoTile, 0, numTiles * 2 * sizeof(*memoTile));
			memoState[1] = 32;
			memoState[2] = (uint32_t)memoBits;
			memoState[4] = width;
			memoState[5] = height;
		}
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
	memset(columnAliveOccupied16, 0, columnOccupiedWidth * sizeof(*columnAliveOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
	memset(rowAliveOccupied16, 0, rowOccupiedWidth * sizeof(*rowAliveOccupied16));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < height >> 4; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the tile row and colour tile rows
		uint16_t *tileGridRow = tileGrid + th * tileGridWidth;
		uint16_t *colourTileRow = colourTileGrid + th * tileGridWidth;
		uint16_t *colourTileHistoryRow = colourTileHistoryGrid + th * tileGridWidth;

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = tileGridRow[tw] | colourTileRow[tw];
			uint32_t currentX = leftX;
			uint32_t origTiles = tiles;

			// compute next colour for each tile in the set
			while (tiles) {
				uint32_t b = 31 - __builtin_clz(tiles);
				tiles &= ~(1 << b);

				leftX = currentX + xSize * (15 - b);

				// mark no cells in this column
				uint32_t colOccupied = 0;
				uint32_t colAliveOccupied = 0;

				// mark no cells in the tile rows
				uint32_t rowOccupied = 0;
				uint32_t rowAliveOccupied = 0;
				uint32_t rowIndex = 32768;

				// clear type mask
				uint32_t typeMask = 0;

				// check whether this tile and its neighbours have valid copies from the previous generation
				// a neighbour without a valid copy was not processed in the previous generation so was empty
				// a neighbour processed last generation without updating its copies is marked stale so the tile can't be checked
				const uint32_t memoCr = leftX << 4;
				const uint32_t tileIndex = th * tileCols + leftX;
				const uint32_t hasWest = (leftX > 0);
				const uint32_t hasEast = (memoCr + 16 < width);
				const uint32_t hasBelow = (th > 0);
				const uint32_t hasAbove = (th < memoTileRows - 1);
				const uint32_t memoInterior = hasWest && hasEast && hasBelow && hasAbove;
				uint32_t memoOK = 0, belowOK = 0, aboveOK = 0, leftOK = 0, rightOK = 0, belowLeftOK = 0, belowRightOK = 0, aboveLeftOK = 0, aboveRightOK = 0;
				if (memoEnabled && memoInterior) {
					const uint32_t memoStale = memoWant | memoStaleBit;
					const uint32_t belowStamp = memoTile[(tileIndex - tileCols) << 1];
					const uint32_t aboveStamp = memoTile[(tileIndex + tileCols) << 1];
					const uint32_t leftStamp = memoTile[(tileIndex - 1) << 1];
					const uint32_t rightStamp = memoTile[(tileIndex + 1) << 1];
					const uint32_t belowLeftStamp = memoTile[(tileIndex - tileCols - 1) << 1];
					const uint32_t belowRightStamp = memoTile[(tileIndex - tileCols + 1) << 1];
					const uint32_t aboveLeftStamp = memoTile[(tileIndex + tileCols - 1) << 1];
					const uint32_t aboveRightStamp = memoTile[(tileIndex + tileCols + 1) << 1];

					// only look for reuse in tiles that had some last generation, re-checking busy tiles every 8 generations
					memoOK = memoTile[tileIndex << 1] == memoWant && ((memoTile[(tileIndex << 1) + 1] >> 1) || (counter & 7) == 0)
						&& belowStamp != memoStale && aboveStamp != memoStale && leftStamp != memoStale && rightStamp != memoStale
						&& belowLeftStamp != memoStale && belowRightStamp != memoStale && aboveLeftStamp != memoStale && aboveRightStamp != memoStale;
					belowOK = memoOK && belowStamp == memoWant;
					aboveOK = memoOK && aboveStamp == memoWant;
					leftOK = memoOK && leftStamp == memoWant;
					rightOK = memoOK && rightStamp == memoWant;
					belowLeftOK = memoOK && belowLeftStamp == memoWant;
					belowRightOK = memoOK && belowRightStamp == memoWant;
					aboveLeftOK = memoOK && aboveLeftStamp == memoWant;
					aboveRightOK = memoOK && aboveRightStamp == memoWant;
				}
				uint32_t memoHits = 0;

				// process each row
				for (uint32_t h = bottomY; h < topY; h++) {
					// get correct starting colour index
					uint32_t cr = (leftX << 4);

					// get the grid and colour grid row
					uint16_t *gridRow = grid + h * gridWidth + leftX;
					uint8_t *colourGridRow = colourGrid + h * colourGridWidth + cr;
					uint8_t *aboveRow = colourGridRow - colourGridWidth;
					uint8_t *belowRow = colourGridRow + colourGridWidth;

					// deal with bottom row of the grid
					if (h == 0) {
						aboveRow = blankColourRow;
					}
					if (h == height - 1) {
						belowRow = blankColourRow;
					}

					// destination to write bit cells
					uint8_t *destRow = outputGrid + h * colourGridWidth + cr;

					// check whether this segment can be reused or skipped
					// done is 1 if the previous output was reused, 2 if the segment was empty, 0 if it must be computed
					uint32_t memoDone = 0;
					uint8_t *const memoDestRow = destRow;
					const uint32_t memoBitIn = *gridRow;
					const uint32_t memoSeg = h * memoSegsPerRow + leftX;
					const uint32_t memoRow = h - bottomY;

					if (memoInterior) {
						const uint8_t *mRow1 = colourGrid + h * colourGridWidth + memoCr;
						const uint8_t *mRow0 = mRow1 - colourGridWidth;
						const uint8_t *mRow2 = mRow1 + colourGridWidth;
						const v128_t origCellsVec = wasm_v128_load(mRow1);
						const v128_t aboveCellsVec = wasm_v128_load(mRow0);
						const v128_t belowCellsVec = wasm_v128_load(mRow2);
						const uint32_t westCell = mRow1[-1], eastCell = mRow1[16];
						const uint32_t aboveWestCell = mRow0[-1], aboveEastCell = mRow0[16];
						const uint32_t belowWestCell = mRow2[-1], belowEastCell = mRow2[16];

						if (memoOK && memoBits[memoSeg << 1] == memoBitIn) {
							const uint8_t *memoInRow = memoIn + h * colourGridWidth + memoCr;
							const uint32_t r = memoRow;
							const v128_t prevAboveVec = (r > 0 || belowOK) ? wasm_v128_load(memoInRow - colourGridWidth) : memoZeroVec;
							const v128_t prevBelowVec = (r < 15 || aboveOK) ? wasm_v128_load(memoInRow + colourGridWidth) : memoZeroVec;
							const v128_t prevCellsVec = wasm_v128_load(memoInRow);
							const uint32_t prevWest = leftOK ? memoInRow[-1] : 0;
							const uint32_t prevEast = rightOK ? memoInRow[16] : 0;
							const uint32_t prevAboveWest = ((r > 0) ? leftOK : belowLeftOK) ? memoInRow[-(int32_t)colourGridWidth - 1] : 0;
							const uint32_t prevAboveEast = ((r > 0) ? rightOK : belowRightOK) ? memoInRow[-(int32_t)colourGridWidth + 16] : 0;
							const uint32_t prevBelowWest = ((r < 15) ? leftOK : aboveLeftOK) ? memoInRow[colourGridWidth - 1] : 0;
							const uint32_t prevBelowEast = ((r < 15) ? rightOK : aboveRightOK) ? memoInRow[colourGridWidth + 16] : 0;

							const v128_t sameVec = wasm_v128_and(wasm_v128_and(wasm_i8x16_eq(aboveCellsVec, prevAboveVec), wasm_i8x16_eq(origCellsVec, prevCellsVec)), wasm_i8x16_eq(belowCellsVec, prevBelowVec));
							if (wasm_i8x16_all_true(sameVec) && westCell == prevWest && eastCell == prevEast
								&& aboveWestCell == prevAboveWest && aboveEastCell == prevAboveEast && belowWestCell == prevBelowWest && belowEastCell == prevBelowEast) {
								// neighbourhood and Life row unchanged so the result is the same as last time
								const v128_t outVec = wasm_v128_load(memoOut + h * colourGridWidth + memoCr);
								wasm_v128_store(memoDestRow, outVec);

								// replay any cells the Life row had cleared: odd states were deaths, state 6 removed births
								const uint32_t memoBitOut = memoBits[(memoSeg << 1) + 1];
								if (memoBitOut != memoBitIn) {
									*gridRow = memoBitOut;
									const uint32_t cleared = memoBitIn & ~memoBitOut;
									const uint32_t oddCells = wasm_i8x16_bitmask(wasm_i8x16_swizzle(wasm_i8x16_shl(origCellsVec, 7), memoReverseVec));
									deaths += __builtin_popcount(cleared & oddCells);
									births -= __builtin_popcount(cleared & ~oddCells);
									population -= __builtin_popcount(cleared);
								}

								// update occupancy (bit 15 is the leftmost cell)
								const uint32_t occupied = wasm_i8x16_bitmask(wasm_i8x16_swizzle(wasm_u8x16_gt(outVec, memoZeroVec), memoReverseVec));
								if (occupied) {
									colOccupied |= occupied;
									rowOccupied |= rowIndex;
									const uint32_t aliveCells = wasm_i8x16_bitmask(wasm_i8x16_swizzle(wasm_i8x16_shl(outVec, 7), memoReverseVec));
									if (aliveCells) {
										colAliveOccupied |= aliveCells;
										rowAliveOccupied |= rowIndex;
									}
								}

								memoDone = 1;
								memoHits++;
							}
						}

						// an empty neighbourhood with no Life cells stays empty
						if (!memoDone && memoBitIn == 0 && !(westCell | eastCell | aboveWestCell | aboveEastCell | belowWestCell | belowEastCell)
							&& !wasm_v128_any_true(wasm_v128_or(wasm_v128_or(aboveCellsVec, origCellsVec), belowCellsVec))) {
							wasm_v128_store(memoDestRow, memoZeroVec);
							memoDone = 2;
						}
					}

					if (!memoDone) {

						// get initial neighbours
						if (cr == 0) {
							c = 0;
						} else {
							c = *(colourGridRow - 1);
						}
						e = *colourGridRow;

						// process each 16bit chunk (16 cells) along the row
						uint32_t nextCell = *gridRow;

						// process each cell in the chunk
						uint32_t colIndex = 1 << 15;
						while (colIndex > 0) {
							// shift neighbourhood left
							n = *aboveRow;
							w = c;
							c = e;
							e = *(colourGridRow + 1);
							s = *belowRow;
							uint32_t value = c;

							// get next column
							colourGridRow++;
							belowRow++;
							aboveRow++;

							// typemask has a bit set per state in the neighbouring cells
							typeMask = (1 << n) | (1 << e) | (1 << w) | (1 << s);

							// handle state 6
							bool process = true;
							if (typeMask & (1 << 6)) {
								process = false;

								if (c == 1) {
									value = 2;
								} else if (c == 3 || c == 5) {
									value = 4;
								} else if (c == 7 || c == 8 || c >= 13) {
									value = 0;
								} else if (c == 9) {
									value = 10;
								} else if (c == 11) {
									value = 12;
								} else {
									process = true;
								}

								// clear cell in bit grid
								if (!process && (nextCell & colIndex)) {
									*gridRow &= ~colIndex;
									if (c & 1) {
										deaths++;
									} else {
										// just born in a cell that state 6 keeps dead
										births--;
									}
									population--;
								}
							}

							// check whether state still needs processing
							if (process) {
								// get cell state from bit grid
								if (nextCell & colIndex) {
									// cell alive
									// was cell alive in this generation
									if ((c & 1) == 0) {
										// cell was dead so has been born now
										switch (c) {
											case 4:
												value = 3;
												break;

											case 6:
												// clear cell in bit grid
												*gridRow &= ~colIndex;
												births--;
												population--;
												break;

											case 8:
												value = 7;
												break;

											default:
												value = 1;
												calc = typeMask & alive9to25;

												if (((typeMask & alive1or3or5or7) == 0) && (__builtin_popcount(calc) == 1)) {
													// the bit index gives the cell state
													value = 31 - __builtin_clz(calc);
												} else {
													calc = typeMask & alive13or15or17or19or21or23or25;
													if ((typeMask & (1 << 3)) && ((typeMask & alive1or5or7or9or11) == 0) && (__builtin_popcount(calc) == 1)) {
														value = 31 - __builtin_clz(calc);
													} else {
														calc = typeMask & alive9or11;
														if ((typeMask & (1 << 7)) && ((typeMask & alive1or3or5or13or15or17or19or21or23or25) == 0) && (__builtin_popcount(calc) == 1)) {
															value = 31 - __builtin_clz(calc);
														} else {
															calc = typeMask & alive7or13or15or17or19or21or23or25;
															if (calc && ((typeMask & alive1or3or5or9or11) == 0)) {
																value = 13;
															}
														}
													}
												}
												break;
										}
									}
								} else {
									// cell dead
									// was cell alive in this generation
									if (c & 1) {
										// cell was alive so has died
										if (c <= 11) {
											if (c == 5) {
												value = 4;
											} else {
												value = c + 1;
											}
										} else {
											value = 0;
										}
									} else {
										// cell is still dead
										if (c >= 14) {
											switch (c) {
												case 14:
													value = 0;
													break;

												case 16:
													if (typeMask & aliveWith14) {
														value = 14;
													}
													break;

												case 18:
													if (typeMask & (1 << 22)) {
														value = 22;
													}
													break;

												case 20:
													if (typeMask & (1 << 18)) {
														value = 18;
													}
													break;

												case 22:
													if (typeMask & (1 << 20)) {
														value = 20;
													}
													break;

												case 24:
													if (typeMask & aliveWith14or18) {
														value = 18;
													}
													break;
											}
										}
									}
								}
							}

							// output new cell state
							*destRow = value;
							destRow++;

							if (value > 0) {
								colOccupied |= colIndex;
								rowOccupied |= rowIndex;

								// update alive tracker
								if (value & 1) {
									colAliveOccupied |= colIndex;
									rowAliveOccupied |= rowIndex;
								}
							}

							// next bit cell
							colIndex >>= 1;
						}

						// next row
					}

					// record the output and Life row for this segment
					if (memoEnabled && memoDone != 1) {
						wasm_v128_store(memoOut + h * colourGridWidth + memoCr, wasm_v128_load(memoDestRow));
						memoBits[memoSeg << 1] = memoBitIn;
						memoBits[(memoSeg << 1) + 1] = *gridRow;
					}

					rowIndex >>= 1;
				}

				// save the number of segments reused and flag whether this tile's copies need updating at the end of the generation
				// (they can't be updated now since neighbouring tiles still need the previous generation's copies)
				// edge tiles are never checked but always keep their copies up to date for their neighbours
				if (memoEnabled) {
					memoTile[(tileIndex << 1) + 1] = memoInterior ? ((memoHits << 1) | (memoHits != 16)) : ((16 << 1) | 1);
				}

				columnOccupied16[leftX] |= colOccupied;
				rowOccupied16[th] |= rowOccupied;
				columnAliveOccupied16[leftX] |= colAliveOccupied;
				rowAliveOccupied16[th] |= rowAliveOccupied;
			}

			// save the tile group
			colourTileRow[tw] = origTiles;
			colourTileHistoryRow[tw] |= origTiles;

			// next tile set
			leftX = currentX + (xSize << 4);
		}

		// next tile row
		bottomY += ySize;
		topY += ySize;
	}

	// return data to JS
	// update the private copies for the tiles processed this generation
	if (memoEnabled) {
		const uint32_t memoStamp = counter + 2;

		for (uint32_t th = 0; th < memoTileRows; th++) {
			const uint16_t *processedRow = colourTileGrid + th * tileGridWidth;

			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t tiles = processedRow[tw];

				while (tiles) {
					const uint32_t bit = 31 - __builtin_clz(tiles);
					tiles &= ~(1 << bit);

					const uint32_t tileX16 = (tw << 4) + (15 - bit);
					const uint32_t tileIndex = th * tileCols + tileX16;
					const uint32_t flags = memoTile[(tileIndex << 1) + 1];
					uint32_t stamp = memoStamp;

					// tiles with no reuse only update their copies on the generation before they are re-checked
					if ((flags >> 1) == 0 && (counter & 7) != 7) {
						stamp |= memoStaleBit;
					} else if (flags & 1) {
						const uint32_t offset = (th << 4) * colourGridWidth + (tileX16 << 4);
						const uint8_t *src = colourGrid + offset;
						uint8_t *mIn = memoIn + offset;

						for (uint32_t y = 0; y < 16; y++) {
							wasm_v128_store(mIn, wasm_v128_load(src));
							src += colourGridWidth;
							mIn += colourGridWidth;
						}
					}

					memoTile[tileIndex << 1] = stamp;
				}
			}
		}

		memoState[0] = counter + 1;
	}

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding boxes
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
	shared = updateBoundingBox(columnAliveOccupied16, columnOccupiedWidth, rowAliveOccupied16, rowOccupiedWidth, width, height, shared);
}


// clear tiles that died
void clearTilesThatDied(
	uint8_t *const grid,
	const uint32_t gridWidth,
	uint16_t *const diedGrid,
	const uint32_t diedGridHeight,
	const uint32_t diedGridWidth,
	const uint32_t xSize,
	const uint32_t ySize,
	const uint32_t tileCols16
) {
	const v128_t zeroVec = wasm_u8x16_splat(0);

	// clear tiles that died in the source
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// process each tile row
	for (uint32_t th = 0; th < diedGridHeight; th++) {
		uint32_t leftX = 0;
		uint16_t *diedRow = diedGrid + th * diedGridWidth;

		// process each tile group in the row
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			uint32_t diedTiles = *(diedRow + tw);

			// process each tile in the group
			if (diedTiles) {
				for (int32_t bit = 15; bit >= 0; bit--) {
					if (diedTiles & (1 << bit)) {

						// clear source cells for double buffering
						uint8_t* gridRow = grid + bottomY * gridWidth + leftX;

						// clear 16x16 cells
						for (uint32_t y = bottomY; y < topY; y++) {
							wasm_v128_store(gridRow, zeroVec);
							gridRow += gridWidth;
						}

					}
					leftX += xSize;
				}
			} else {
				leftX += xSize << 4;
			}
		}
		bottomY += ySize;
		topY += ySize;
	}
}


// compute the next state of one cell for the Investigator rule with Moore neighbourhood
static inline uint32_t investigatorCellMoore(const uint8_t *const ruleArray, const uint8_t *const nextStateInvestigator, const uint32_t c, const uint32_t nw, const uint32_t n, const uint32_t ne, const uint32_t w, const uint32_t e, const uint32_t sw, const uint32_t s, const uint32_t se) {
	const uint32_t deadForcer = (1 << 2) | (1 << 3) | (1 << 6) | (1 << 7) | (1 << 14) | (1 << 16);
	const uint32_t birthForcer = (1 << 8) | (1 << 9) | (1 << 12) | (1 << 13) | (1 << 14);
	const uint32_t requireState1 = (1 << 15) | (1 << 16);
	const uint32_t treatIfDead = (1 << 1) | (1 << 2) | (1 << 4) | (1 << 6) | (1 << 8) | (1 << 10) | (1 << 12) | (1 << 15) |  (1 << 16) | (1 << 17) | (1 << 19);
	const uint32_t treatIfAlive = treatIfDead ^ ((1 << 17) | (1 << 18) | (1 << 19) | (1 << 20));

	// check for higher states
	if (c >= 2) {
		return nextStateInvestigator[c];
	}

	// typemask has a bit set per state in the neighbouring cells
	const uint32_t typeMask = (1 << nw) | (1 << n) | (1 << ne) | (1 << w) | (1 << e) | (1 << sw) | (1 << s) | (1 << se);

	// check for all cells dead
	if (typeMask == 1 && c == 0) {
		return 0;
	}

	if (typeMask & (c ? deadForcer : birthForcer)) {
		return 1 - c;
	}

	if (!c && (typeMask & requireState1) && !(typeMask & 2)) {
		return 0;
	}

	const uint32_t treat = c ? treatIfAlive : treatIfDead;
	return ruleArray[
				(((treat >> sw) & 1) << 8) |
				(((treat >> s) & 1) << 7) |
				(((treat >> se) & 1) << 6) |
				(((treat >> w) & 1) << 5) |
				(c << 4) |
				(((treat >> e) & 1) << 3) |
				(((treat >> nw) & 1) << 2) |
				(((treat >> n) & 1) << 1) |
				((treat >> ne) & 1)];
}

EMSCRIPTEN_KEEPALIVE
// compute Investigator rule next generation for Moore neighbourhood
void nextGenerationInvestigatorMoore(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const ruleArray8,
	uint8_t *const ruleAltArray8,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t altSpecified,
	const uint8_t *nextStateInvestigator,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint8_t *const memoIn,
	uint8_t *const memoOut,
	uint32_t *const memoState
) {
	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// next state of a cell whose Moore neighbourhood is entirely state 0
	// if this is 0 then any 16 cell row segment with no non-zero cells in or around it can be skipped
	const uint32_t zeroState = 0;
	const uint32_t skipEmpty = (zeroState == 0);


	// unchanged neighbourhood reuse
	// memoIn and memoOut are private copies (same layout as the colour grid) of the input and output of each tile
	// the last time it was processed, memoState holds a header followed by two words per tile: a stamp, and the number
	// of segments reused last generation shifted left one with bit 0 set if the copies need updating
	// a tile's copies are only used if it was processed in the immediately previous generation, and a 16 cell
	// segment's previous output is only reused if its whole Moore neighbourhood is byte identical to last time
	// header: [0] expected counter, [1] ruleArray8, [2] nextStateInvestigator, [3] neighbourhood, [4] width, [5] height, [6] rule hash, [7] state table hash
	const uint32_t memoEnabled = (memoState != 0) && !altSpecified;

	// fingerprint the rule array and higher state table so a rule change in place invalidates the saved state
	uint32_t memoRuleHash = 0, memoNextHash = 0;
	if (memoEnabled) {
		v128_t h = wasm_u8x16_splat(0);
		for (uint32_t i = 0; i < 512; i += 16) {
			h = wasm_i32x4_add(wasm_i32x4_mul(h, wasm_i32x4_splat(0x01000193)), wasm_v128_load(ruleArray8 + i));
		}
		memoRuleHash = wasm_i32x4_extract_lane(h, 0) ^ (wasm_i32x4_extract_lane(h, 1) * 3) ^ (wasm_i32x4_extract_lane(h, 2) * 5) ^ (wasm_i32x4_extract_lane(h, 3) * 7);
		h = wasm_i32x4_add(wasm_i32x4_mul(wasm_v128_load(nextStateInvestigator), wasm_i32x4_splat(0x01000193)), wasm_v128_load(nextStateInvestigator + 16));
		memoNextHash = wasm_i32x4_extract_lane(h, 0) ^ (wasm_i32x4_extract_lane(h, 1) * 3) ^ (wasm_i32x4_extract_lane(h, 2) * 5) ^ (wasm_i32x4_extract_lane(h, 3) * 7);
	}
	const uint32_t numTiles = tileRows * tileCols;
	uint32_t *const memoTile = memoState + 8;
	const uint32_t memoWant = counter + 1;
	const uint32_t memoStaleBit = 0x80000000;

	if (memoEnabled) {
		// invalidate everything if this is not the generation after the last one processed, or the rule or grid changed
		if (memoState[0] != counter || memoState[1] != (uint32_t)ruleArray8 || memoState[2] != (uint32_t)nextStateInvestigator || memoState[3] != 12 || memoState[6] != memoRuleHash || memoState[7] != memoNextHash || memoState[4] != width || memoState[5] != height) {
			memset(memoTile, 0, numTiles * 2 * sizeof(*memoTile));
			memoState[1] = (uint32_t)ruleArray8;
			memoState[2] = (uint32_t)nextStateInvestigator;
			memoState[3] = 12;
			memoState[6] = memoRuleHash;
			memoState[7] = memoNextHash;
			memoState[4] = width;
			memoState[5] = height;
		}
	}

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;
	uint8_t *ruleArray = ruleArray8;

	// select the correct grid
	if (counter & 1) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
		if (altSpecified) {
			ruleArray = ruleAltArray8;
		}
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t rowIndex = 32768;

						// whether the cell to the right of the tile is inside the grid
						const uint32_t hasEast = (leftX + 16 < width);

						// check whether this tile and its neighbours have valid copies from the previous generation
						// a neighbour without a valid copy was not processed in the previous generation so was empty
						const uint32_t tileIndex = th * tileCols + (leftX >> 4);
						// only look for reuse in tiles that had some last generation, re-checking busy tiles every 8 generations
						// a neighbour processed last generation without updating its copies is marked stale so the tile can't be checked
						// the Moore neighbourhood also needs the four diagonal tiles for the corner cells
						const uint32_t hasWest = (leftX > 0);
						const uint32_t hasBelow = (th > 0);
						const uint32_t hasAbove = (th < tileRows - 1);
						const uint32_t belowStamp = hasBelow ? memoTile[(tileIndex - tileCols) << 1] : 0;
						const uint32_t aboveStamp = hasAbove ? memoTile[(tileIndex + tileCols) << 1] : 0;
						const uint32_t leftStamp = hasWest ? memoTile[(tileIndex - 1) << 1] : 0;
						const uint32_t rightStamp = hasEast ? memoTile[(tileIndex + 1) << 1] : 0;
						const uint32_t belowLeftStamp = (hasBelow && hasWest) ? memoTile[(tileIndex - tileCols - 1) << 1] : 0;
						const uint32_t belowRightStamp = (hasBelow && hasEast) ? memoTile[(tileIndex - tileCols + 1) << 1] : 0;
						const uint32_t aboveLeftStamp = (hasAbove && hasWest) ? memoTile[(tileIndex + tileCols - 1) << 1] : 0;
						const uint32_t aboveRightStamp = (hasAbove && hasEast) ? memoTile[(tileIndex + tileCols + 1) << 1] : 0;
						const uint32_t memoStale = memoWant | memoStaleBit;
						const uint32_t memoOK = memoEnabled && memoTile[tileIndex << 1] == memoWant && ((memoTile[(tileIndex << 1) + 1] >> 1) || (counter & 7) == 0)
							&& belowStamp != memoStale && aboveStamp != memoStale && leftStamp != memoStale && rightStamp != memoStale
							&& belowLeftStamp != memoStale && belowRightStamp != memoStale && aboveLeftStamp != memoStale && aboveRightStamp != memoStale;
						const uint32_t belowOK = memoOK && belowStamp == memoWant;
						const uint32_t aboveOK = memoOK && aboveStamp == memoWant;
						const uint32_t leftOK = memoOK && leftStamp == memoWant;
						const uint32_t rightOK = memoOK && rightStamp == memoWant;
						const uint32_t belowLeftOK = memoOK && belowLeftStamp == memoWant;
						const uint32_t belowRightOK = memoOK && belowRightStamp == memoWant;
						const uint32_t aboveLeftOK = memoOK && aboveLeftStamp == memoWant;
						const uint32_t aboveRightOK = memoOK && aboveRightStamp == memoWant;
						uint32_t memoHits = 0;
						const uint8_t *memoInRow = memoIn + bottomY * colourGridWidth + leftX;
						const uint8_t *memoOutRow = memoOut + bottomY * colourGridWidth + leftX;

						// process each row of the tile
						const uint8_t *gridRow1 = grid + bottomY * colourGridWidth + leftX;
						uint8_t *nextRow = nextGrid + bottomY * colourGridWidth + leftX;

						// blank row aligned with this tile so the corner cells can be read at the grid edges
						const uint8_t *blankRow = blankColourRow + leftX;

						for (uint32_t y = bottomY, r = 0; y < topY; y++, r++) {
							// get the rows above and below handling the grid edges
							const uint8_t *gridRow0 = (y > 0) ? gridRow1 - colourGridWidth : blankRow;
							const uint8_t *gridRow2 = (y < height - 1) ? gridRow1 + colourGridWidth : blankRow;

							// get the 16 cells in this row and the rows above and below
							const v128_t origCellsVec = wasm_v128_load(gridRow1);
							const v128_t aboveCellsVec = wasm_v128_load(gridRow0);
							const v128_t belowCellsVec = wasm_v128_load(gridRow2);

							// get the cells either side of the three rows
							const uint32_t westCell = hasWest ? gridRow1[-1] : 0;
							const uint32_t eastCell = hasEast ? gridRow1[16] : 0;
							const uint32_t aboveWestCell = hasWest ? gridRow0[-1] : 0;
							const uint32_t aboveEastCell = hasEast ? gridRow0[16] : 0;
							const uint32_t belowWestCell = hasWest ? gridRow2[-1] : 0;
							const uint32_t belowEastCell = hasEast ? gridRow2[16] : 0;
							const uint32_t edgeCells = westCell | eastCell | aboveWestCell | aboveEastCell | belowWestCell | belowEastCell;

							// check whether the neighbourhood is unchanged since the previous generation
							uint32_t memoHit = 0;
							if (memoOK) {
								const v128_t prevAboveVec = (r > 0 || belowOK) ? wasm_v128_load(memoInRow - colourGridWidth) : zeroVec;
								const v128_t prevBelowVec = (r < 15 || aboveOK) ? wasm_v128_load(memoInRow + colourGridWidth) : zeroVec;
								const v128_t prevCellsVec = wasm_v128_load(memoInRow);
								const uint32_t prevWest = leftOK ? memoInRow[-1] : 0;
								const uint32_t prevEast = rightOK ? memoInRow[16] : 0;
								const uint32_t prevAboveWest = ((r > 0) ? leftOK : belowLeftOK) ? memoInRow[-(int32_t)colourGridWidth - 1] : 0;
								const uint32_t prevAboveEast = ((r > 0) ? rightOK : belowRightOK) ? memoInRow[-(int32_t)colourGridWidth + 16] : 0;
								const uint32_t prevBelowWest = ((r < 15) ? leftOK : aboveLeftOK) ? memoInRow[colourGridWidth - 1] : 0;
								const uint32_t prevBelowEast = ((r < 15) ? rightOK : aboveRightOK) ? memoInRow[colourGridWidth + 16] : 0;

								const v128_t sameVec = wasm_v128_and(wasm_v128_and(wasm_i8x16_eq(aboveCellsVec, prevAboveVec), wasm_i8x16_eq(origCellsVec, prevCellsVec)), wasm_i8x16_eq(belowCellsVec, prevBelowVec));
								memoHit = wasm_i8x16_all_true(sameVec) && westCell == prevWest && eastCell == prevEast
									&& aboveWestCell == prevAboveWest && aboveEastCell == prevAboveEast && belowWestCell == prevBelowWest && belowEastCell == prevBelowEast;
							}

							if (!memoHit && skipEmpty && !(edgeCells || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(aboveCellsVec, origCellsVec), belowCellsVec)))) {
								// every cell's neighbourhood is all zero so every next state is zero
								// there are no births, deaths or population and no occupancy to record
								wasm_v128_store(nextRow, zeroVec);
							} else {
								v128_t newCellsVec;

								if (memoHit) {
									// neighbourhood unchanged so the next states are the same as last time
									newCellsVec = wasm_v128_load(memoOutRow);
									wasm_v128_store(nextRow, newCellsVec);
									memoHits++;
								} else {
									// compute the next state for each of the 16 cells
									uint32_t nw = aboveWestCell, n = gridRow0[0];
									uint32_t w = westCell, c = gridRow1[0];
									uint32_t sw = belowWestCell, s = gridRow2[0];

									for (uint32_t i = 0; i < 16; i++) {
										const uint32_t ne = (i < 15) ? gridRow0[i + 1] : aboveEastCell;
										const uint32_t e = (i < 15) ? gridRow1[i + 1] : eastCell;
										const uint32_t se = (i < 15) ? gridRow2[i + 1] : belowEastCell;
										nextRow[i] = investigatorCellMoore(ruleArray, nextStateInvestigator, c, nw, n, ne, w, e, sw, s, se);

										// shift neighbourhood left
										nw = n;
										n = ne;
										w = c;
										c = e;
										sw = s;
										s = se;
									}

									// load new row
									newCellsVec = wasm_v128_load(nextRow);
								}

								// get original alive cells
								v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
								uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

								// get new alive cells
								v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
								uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

								// update births and deaths
								births += __builtin_popcount(newAlive & ~origAlive);
								deaths += __builtin_popcount(origAlive & ~newAlive);

								// get new alive cells in correct order
								newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
								newAlive = wasm_i8x16_bitmask(newAliveVec);

								// update population
								population += __builtin_popcount(newAlive);

								// check if any cell was alive in the source
								anyAlive |= origAlive;

								if (newAlive) {
									colOccupied |= newAlive;
									rowOccupied |= rowIndex;
								}
							}

							// next row
							rowIndex >>= 1;
							gridRow1 += colourGridWidth;
							nextRow += colourGridWidth;
							memoInRow += colourGridWidth;
							memoOutRow += colourGridWidth;
						}

						// save the number of segments reused and flag whether this tile's copies need updating at the end of the generation
						// (they can't be updated now since neighbouring tiles still need the previous generation's copies)
						if (memoEnabled) {
							memoTile[(tileIndex << 1) + 1] = (memoHits << 1) | (memoHits != 16);
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// update the private copies for the tiles processed this generation
	// this must happen before the source tiles that died are cleared
	if (memoEnabled) {
		const uint32_t memoStamp = counter + 2;
		uint32_t memoBottomY = 0;

		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *tileRow = tileGrid + th * tileGridWidth;

			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t tiles = tileRow[tw];

				while (tiles) {
					const uint32_t bit = 31 - __builtin_clz(tiles);
					tiles &= ~(1 << bit);

					const uint32_t leftX = ((tw << 4) + (15 - bit)) * xSize;
					const uint32_t tileIndex = th * tileCols + (leftX >> 4);

					// copy the input and output if any segment was not reused
					// tiles with no reuse only update their copies on the generation before they are re-checked
					const uint32_t flags = memoTile[(tileIndex << 1) + 1];
					uint32_t stamp = memoStamp;

					if ((flags >> 1) == 0 && (counter & 7) != 7) {
						// mark the copies stale
						stamp |= memoStaleBit;
					} else if (flags & 1) {
						const uint32_t offset = memoBottomY * colourGridWidth + leftX;
						const uint8_t *src = grid + offset;
						const uint8_t *dest = nextGrid + offset;
						uint8_t *mIn = memoIn + offset;
						uint8_t *mOut = memoOut + offset;

						for (uint32_t y = 0; y < ySize; y++) {
							wasm_v128_store(mIn, wasm_v128_load(src));
							wasm_v128_store(mOut, wasm_v128_load(dest));
							src += colourGridWidth;
							dest += colourGridWidth;
							mIn += colourGridWidth;
							mOut += colourGridWidth;
						}
					}

					// mark the copies as valid (or stale) for the next generation
					memoTile[tileIndex << 1] = stamp;
				}
			}

			memoBottomY += ySize;
		}

		memoState[0] = counter + 1;
	}

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}


// compute the next state of one cell for the Investigator rule with hexagonal neighbourhood
static inline uint32_t investigatorCellHex(const uint8_t *const ruleArray, const uint8_t *const nextStateInvestigator, const uint32_t c, const uint32_t nw, const uint32_t n, const uint32_t w, const uint32_t e, const uint32_t s, const uint32_t se) {
	const uint32_t deadForcer = (1 << 2) | (1 << 3) | (1 << 6) | (1 << 7) | (1 << 14) | (1 << 16);
	const uint32_t birthForcer = (1 << 8) | (1 << 9) | (1 << 12) | (1 << 13) | (1 << 14);
	const uint32_t requireState1 = (1 << 15) | (1 << 16);
	const uint32_t treatIfDead = (1 << 1) | (1 << 2) | (1 << 4) | (1 << 6) | (1 << 8) | (1 << 10) | (1 << 12) | (1 << 15) |  (1 << 16) | (1 << 17) | (1 << 19);
	const uint32_t treatIfAlive = treatIfDead ^ ((1 << 17) | (1 << 18) | (1 << 19) | (1 << 20));

	// check for higher states
	if (c >= 2) {
		return nextStateInvestigator[c];
	}

	// typemask has a bit set per state in the neighbouring cells
	const uint32_t typeMask = (1 << nw) | (1 << n) | (1 << w) | (1 << e) | (1 << s) | (1 << se);

	// check for all cells dead
	if (typeMask == 1 && c == 0) {
		return 0;
	}

	if (typeMask & (c ? deadForcer : birthForcer)) {
		return 1 - c;
	}

	if (!c && (typeMask & requireState1) && !(typeMask & 2)) {
		return 0;
	}

	const uint32_t treat = c ? treatIfAlive : treatIfDead;
	return ruleArray[
				(((treat >> s) & 1) << 7) |
				(((treat >> se) & 1) << 6) |
				(((treat >> w) & 1) << 5) |
				(c << 4) |
				(((treat >> e) & 1) << 3) |
				(((treat >> nw) & 1) << 2) |
				(((treat >> n) & 1) << 1)];
}

EMSCRIPTEN_KEEPALIVE
// compute Investigator rule next generation for hexagonal neighbourhood
void nextGenerationInvestigatorHex(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const ruleArray8,
	uint8_t *const ruleAltArray8,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t altSpecified,
	const uint8_t *nextStateInvestigator,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint8_t *const memoIn,
	uint8_t *const memoOut,
	uint32_t *const memoState
) {
	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// next state of a cell whose hexagonal neighbourhood is entirely state 0
	// if this is 0 then any 16 cell row segment with no non-zero cells in or around it can be skipped
	const uint32_t zeroState = 0;
	const uint32_t skipEmpty = (zeroState == 0);


	// unchanged neighbourhood reuse
	// memoIn and memoOut are private copies (same layout as the colour grid) of the input and output of each tile
	// the last time it was processed, memoState holds a header followed by two words per tile: a stamp, and the number
	// of segments reused last generation shifted left one with bit 0 set if the copies need updating
	// a tile's copies are only used if it was processed in the immediately previous generation, and a 16 cell
	// segment's previous output is only reused if its whole Moore neighbourhood (a superset of the hexagonal one) is byte identical to last time
	// header: [0] expected counter, [1] ruleArray8, [2] nextStateInvestigator, [3] neighbourhood, [4] width, [5] height, [6] rule hash, [7] state table hash
	const uint32_t memoEnabled = (memoState != 0) && !altSpecified;

	// fingerprint the rule array and higher state table so a rule change in place invalidates the saved state
	uint32_t memoRuleHash = 0, memoNextHash = 0;
	if (memoEnabled) {
		v128_t h = wasm_u8x16_splat(0);
		for (uint32_t i = 0; i < 256; i += 16) {
			h = wasm_i32x4_add(wasm_i32x4_mul(h, wasm_i32x4_splat(0x01000193)), wasm_v128_load(ruleArray8 + i));
		}
		memoRuleHash = wasm_i32x4_extract_lane(h, 0) ^ (wasm_i32x4_extract_lane(h, 1) * 3) ^ (wasm_i32x4_extract_lane(h, 2) * 5) ^ (wasm_i32x4_extract_lane(h, 3) * 7);
		h = wasm_i32x4_add(wasm_i32x4_mul(wasm_v128_load(nextStateInvestigator), wasm_i32x4_splat(0x01000193)), wasm_v128_load(nextStateInvestigator + 16));
		memoNextHash = wasm_i32x4_extract_lane(h, 0) ^ (wasm_i32x4_extract_lane(h, 1) * 3) ^ (wasm_i32x4_extract_lane(h, 2) * 5) ^ (wasm_i32x4_extract_lane(h, 3) * 7);
	}
	const uint32_t numTiles = tileRows * tileCols;
	uint32_t *const memoTile = memoState + 8;
	const uint32_t memoWant = counter + 1;
	const uint32_t memoStaleBit = 0x80000000;

	if (memoEnabled) {
		// invalidate everything if this is not the generation after the last one processed, or the rule or grid changed
		if (memoState[0] != counter || memoState[1] != (uint32_t)ruleArray8 || memoState[2] != (uint32_t)nextStateInvestigator || memoState[3] != 13 || memoState[6] != memoRuleHash || memoState[7] != memoNextHash || memoState[4] != width || memoState[5] != height) {
			memset(memoTile, 0, numTiles * 2 * sizeof(*memoTile));
			memoState[1] = (uint32_t)ruleArray8;
			memoState[2] = (uint32_t)nextStateInvestigator;
			memoState[3] = 13;
			memoState[6] = memoRuleHash;
			memoState[7] = memoNextHash;
			memoState[4] = width;
			memoState[5] = height;
		}
	}

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;
	uint8_t *ruleArray = ruleArray8;

	// select the correct grid
	if (counter & 1) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
		if (altSpecified) {
			ruleArray = ruleAltArray8;
		}
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t rowIndex = 32768;

						// whether the cell to the right of the tile is inside the grid
						const uint32_t hasEast = (leftX + 16 < width);

						// check whether this tile and its neighbours have valid copies from the previous generation
						// a neighbour without a valid copy was not processed in the previous generation so was empty
						const uint32_t tileIndex = th * tileCols + (leftX >> 4);
						// only look for reuse in tiles that had some last generation, re-checking busy tiles every 8 generations
						// a neighbour processed last generation without updating its copies is marked stale so the tile can't be checked
						// the Moore neighbourhood also needs the four diagonal tiles for the corner cells
						const uint32_t hasWest = (leftX > 0);
						const uint32_t hasBelow = (th > 0);
						const uint32_t hasAbove = (th < tileRows - 1);
						const uint32_t belowStamp = hasBelow ? memoTile[(tileIndex - tileCols) << 1] : 0;
						const uint32_t aboveStamp = hasAbove ? memoTile[(tileIndex + tileCols) << 1] : 0;
						const uint32_t leftStamp = hasWest ? memoTile[(tileIndex - 1) << 1] : 0;
						const uint32_t rightStamp = hasEast ? memoTile[(tileIndex + 1) << 1] : 0;
						const uint32_t belowLeftStamp = (hasBelow && hasWest) ? memoTile[(tileIndex - tileCols - 1) << 1] : 0;
						const uint32_t belowRightStamp = (hasBelow && hasEast) ? memoTile[(tileIndex - tileCols + 1) << 1] : 0;
						const uint32_t aboveLeftStamp = (hasAbove && hasWest) ? memoTile[(tileIndex + tileCols - 1) << 1] : 0;
						const uint32_t aboveRightStamp = (hasAbove && hasEast) ? memoTile[(tileIndex + tileCols + 1) << 1] : 0;
						const uint32_t memoStale = memoWant | memoStaleBit;
						const uint32_t memoOK = memoEnabled && memoTile[tileIndex << 1] == memoWant && ((memoTile[(tileIndex << 1) + 1] >> 1) || (counter & 7) == 0)
							&& belowStamp != memoStale && aboveStamp != memoStale && leftStamp != memoStale && rightStamp != memoStale
							&& belowLeftStamp != memoStale && belowRightStamp != memoStale && aboveLeftStamp != memoStale && aboveRightStamp != memoStale;
						const uint32_t belowOK = memoOK && belowStamp == memoWant;
						const uint32_t aboveOK = memoOK && aboveStamp == memoWant;
						const uint32_t leftOK = memoOK && leftStamp == memoWant;
						const uint32_t rightOK = memoOK && rightStamp == memoWant;
						const uint32_t belowLeftOK = memoOK && belowLeftStamp == memoWant;
						const uint32_t belowRightOK = memoOK && belowRightStamp == memoWant;
						const uint32_t aboveLeftOK = memoOK && aboveLeftStamp == memoWant;
						const uint32_t aboveRightOK = memoOK && aboveRightStamp == memoWant;
						uint32_t memoHits = 0;
						const uint8_t *memoInRow = memoIn + bottomY * colourGridWidth + leftX;
						const uint8_t *memoOutRow = memoOut + bottomY * colourGridWidth + leftX;

						// process each row of the tile
						const uint8_t *gridRow1 = grid + bottomY * colourGridWidth + leftX;
						uint8_t *nextRow = nextGrid + bottomY * colourGridWidth + leftX;

						// blank row aligned with this tile so the corner cells can be read at the grid edges
						const uint8_t *blankRow = blankColourRow + leftX;

						for (uint32_t y = bottomY, r = 0; y < topY; y++, r++) {
							// get the rows above and below handling the grid edges
							const uint8_t *gridRow0 = (y > 0) ? gridRow1 - colourGridWidth : blankRow;
							const uint8_t *gridRow2 = (y < height - 1) ? gridRow1 + colourGridWidth : blankRow;

							// get the 16 cells in this row and the rows above and below
							const v128_t origCellsVec = wasm_v128_load(gridRow1);
							const v128_t aboveCellsVec = wasm_v128_load(gridRow0);
							const v128_t belowCellsVec = wasm_v128_load(gridRow2);

							// get the cells either side of the three rows
							const uint32_t westCell = hasWest ? gridRow1[-1] : 0;
							const uint32_t eastCell = hasEast ? gridRow1[16] : 0;
							const uint32_t aboveWestCell = hasWest ? gridRow0[-1] : 0;
							const uint32_t aboveEastCell = hasEast ? gridRow0[16] : 0;
							const uint32_t belowWestCell = hasWest ? gridRow2[-1] : 0;
							const uint32_t belowEastCell = hasEast ? gridRow2[16] : 0;
							const uint32_t edgeCells = westCell | eastCell | aboveWestCell | aboveEastCell | belowWestCell | belowEastCell;

							// check whether the neighbourhood is unchanged since the previous generation
							uint32_t memoHit = 0;
							if (memoOK) {
								const v128_t prevAboveVec = (r > 0 || belowOK) ? wasm_v128_load(memoInRow - colourGridWidth) : zeroVec;
								const v128_t prevBelowVec = (r < 15 || aboveOK) ? wasm_v128_load(memoInRow + colourGridWidth) : zeroVec;
								const v128_t prevCellsVec = wasm_v128_load(memoInRow);
								const uint32_t prevWest = leftOK ? memoInRow[-1] : 0;
								const uint32_t prevEast = rightOK ? memoInRow[16] : 0;
								const uint32_t prevAboveWest = ((r > 0) ? leftOK : belowLeftOK) ? memoInRow[-(int32_t)colourGridWidth - 1] : 0;
								const uint32_t prevAboveEast = ((r > 0) ? rightOK : belowRightOK) ? memoInRow[-(int32_t)colourGridWidth + 16] : 0;
								const uint32_t prevBelowWest = ((r < 15) ? leftOK : aboveLeftOK) ? memoInRow[colourGridWidth - 1] : 0;
								const uint32_t prevBelowEast = ((r < 15) ? rightOK : aboveRightOK) ? memoInRow[colourGridWidth + 16] : 0;

								const v128_t sameVec = wasm_v128_and(wasm_v128_and(wasm_i8x16_eq(aboveCellsVec, prevAboveVec), wasm_i8x16_eq(origCellsVec, prevCellsVec)), wasm_i8x16_eq(belowCellsVec, prevBelowVec));
								memoHit = wasm_i8x16_all_true(sameVec) && westCell == prevWest && eastCell == prevEast
									&& aboveWestCell == prevAboveWest && aboveEastCell == prevAboveEast && belowWestCell == prevBelowWest && belowEastCell == prevBelowEast;
							}

							if (!memoHit && skipEmpty && !(edgeCells || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(aboveCellsVec, origCellsVec), belowCellsVec)))) {
								// every cell's neighbourhood is all zero so every next state is zero
								// there are no births, deaths or population and no occupancy to record
								wasm_v128_store(nextRow, zeroVec);
							} else {
								v128_t newCellsVec;

								if (memoHit) {
									// neighbourhood unchanged so the next states are the same as last time
									newCellsVec = wasm_v128_load(memoOutRow);
									wasm_v128_store(nextRow, newCellsVec);
									memoHits++;
								} else {
									// compute the next state for each of the 16 cells
									// (ne is only used to shift into n since the hexagonal neighbourhood has no ne or sw)
									uint32_t nw = aboveWestCell, n = gridRow0[0];
									uint32_t w = westCell, c = gridRow1[0];
									uint32_t s = gridRow2[0];

									for (uint32_t i = 0; i < 16; i++) {
										const uint32_t ne = (i < 15) ? gridRow0[i + 1] : aboveEastCell;
										const uint32_t e = (i < 15) ? gridRow1[i + 1] : eastCell;
										const uint32_t se = (i < 15) ? gridRow2[i + 1] : belowEastCell;
										nextRow[i] = investigatorCellHex(ruleArray, nextStateInvestigator, c, nw, n, w, e, s, se);

										// shift neighbourhood left
										nw = n;
										n = ne;
										w = c;
										c = e;
										s = se;
									}

									// load new row
									newCellsVec = wasm_v128_load(nextRow);
								}

								// get original alive cells
								v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
								uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

								// get new alive cells
								v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
								uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

								// update births and deaths
								births += __builtin_popcount(newAlive & ~origAlive);
								deaths += __builtin_popcount(origAlive & ~newAlive);

								// get new alive cells in correct order
								newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
								newAlive = wasm_i8x16_bitmask(newAliveVec);

								// update population
								population += __builtin_popcount(newAlive);

								// check if any cell was alive in the source
								anyAlive |= origAlive;

								if (newAlive) {
									colOccupied |= newAlive;
									rowOccupied |= rowIndex;
								}
							}

							// next row
							rowIndex >>= 1;
							gridRow1 += colourGridWidth;
							nextRow += colourGridWidth;
							memoInRow += colourGridWidth;
							memoOutRow += colourGridWidth;
						}

						// save the number of segments reused and flag whether this tile's copies need updating at the end of the generation
						// (they can't be updated now since neighbouring tiles still need the previous generation's copies)
						if (memoEnabled) {
							memoTile[(tileIndex << 1) + 1] = (memoHits << 1) | (memoHits != 16);
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// update the private copies for the tiles processed this generation
	// this must happen before the source tiles that died are cleared
	if (memoEnabled) {
		const uint32_t memoStamp = counter + 2;
		uint32_t memoBottomY = 0;

		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *tileRow = tileGrid + th * tileGridWidth;

			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t tiles = tileRow[tw];

				while (tiles) {
					const uint32_t bit = 31 - __builtin_clz(tiles);
					tiles &= ~(1 << bit);

					const uint32_t leftX = ((tw << 4) + (15 - bit)) * xSize;
					const uint32_t tileIndex = th * tileCols + (leftX >> 4);

					// copy the input and output if any segment was not reused
					// tiles with no reuse only update their copies on the generation before they are re-checked
					const uint32_t flags = memoTile[(tileIndex << 1) + 1];
					uint32_t stamp = memoStamp;

					if ((flags >> 1) == 0 && (counter & 7) != 7) {
						// mark the copies stale
						stamp |= memoStaleBit;
					} else if (flags & 1) {
						const uint32_t offset = memoBottomY * colourGridWidth + leftX;
						const uint8_t *src = grid + offset;
						const uint8_t *dest = nextGrid + offset;
						uint8_t *mIn = memoIn + offset;
						uint8_t *mOut = memoOut + offset;

						for (uint32_t y = 0; y < ySize; y++) {
							wasm_v128_store(mIn, wasm_v128_load(src));
							wasm_v128_store(mOut, wasm_v128_load(dest));
							src += colourGridWidth;
							dest += colourGridWidth;
							mIn += colourGridWidth;
							mOut += colourGridWidth;
						}
					}

					// mark the copies as valid (or stale) for the next generation
					memoTile[tileIndex << 1] = stamp;
				}
			}

			memoBottomY += ySize;
		}

		memoState[0] = counter + 1;
	}

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}


// compute the next state of one cell for the Investigator rule with von Neumann neighbourhood
static inline uint32_t investigatorCellVN(const uint8_t *const ruleArray, const uint8_t *const nextStateInvestigator, const uint32_t c, const uint32_t n, const uint32_t w, const uint32_t e, const uint32_t s) {
	const uint32_t deadForcer = (1 << 2) | (1 << 3) | (1 << 6) | (1 << 7) | (1 << 14) | (1 << 16);
	const uint32_t birthForcer = (1 << 8) | (1 << 9) | (1 << 12) | (1 << 13) | (1 << 14);
	const uint32_t requireState1 = (1 << 15) | (1 << 16);
	const uint32_t treatIfDead = (1 << 1) | (1 << 2) | (1 << 4) | (1 << 6) | (1 << 8) | (1 << 10) | (1 << 12) | (1 << 15) |  (1 << 16) | (1 << 17) | (1 << 19);
	const uint32_t treatIfAlive = treatIfDead ^ ((1 << 17) | (1 << 18) | (1 << 19) | (1 << 20));

	// check for higher states
	if (c >= 2) {
		return nextStateInvestigator[c];
	}

	// typemask has a bit set per state in the neighbouring cells
	const uint32_t typeMask = (1 << n) | (1 << w) | (1 << e) | (1 << s);

	// check for all cells dead
	if (typeMask == 1 && c == 0) {
		return 0;
	}

	if (typeMask & (c ? deadForcer : birthForcer)) {
		return 1 - c;
	}

	if (!c && (typeMask & requireState1) && !(typeMask & 2)) {
		return 0;
	}

	const uint32_t treat = c ? treatIfAlive : treatIfDead;
	return ruleArray[
				(((treat >> s) & 1) << 7) |
				(((treat >> w) & 1) << 5) |
				(c << 4) |
				(((treat >> e) & 1) << 3) |
				(((treat >> n) & 1) << 1)];
}

EMSCRIPTEN_KEEPALIVE
// compute Investigator rule next generation for von Neumann neighbourhood
void nextGenerationInvestigatorVN(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const ruleArray8,
	uint8_t *const ruleAltArray8,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t altSpecified,
	const uint8_t *nextStateInvestigator,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint8_t *const memoIn,
	uint8_t *const memoOut,
	uint32_t *const memoState
) {
	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// next state of a cell whose von Neumann neighbourhood is entirely state 0
	// if this is 0 then any 16 cell row segment with no non-zero cells in or around it can be skipped
	const uint32_t zeroState = 0;
	const uint32_t skipEmpty = (zeroState == 0);


	// unchanged neighbourhood reuse
	// memoIn and memoOut are private copies (same layout as the colour grid) of the input and output of each tile
	// the last time it was processed, memoState holds a header followed by two words per tile: a stamp, and the number
	// of segments reused last generation shifted left one with bit 0 set if the copies need updating
	// a tile's copies are only used if it was processed in the immediately previous generation, and a 16 cell
	// segment's previous output is only reused if its whole von Neumann neighbourhood is byte identical to last time
	// header: [0] expected counter, [1] ruleArray8, [2] nextStateInvestigator, [3] neighbourhood, [4] width, [5] height, [6] rule hash, [7] state table hash
	const uint32_t memoEnabled = (memoState != 0) && !altSpecified;

	// fingerprint the rule array and higher state table so a rule change in place invalidates the saved state
	uint32_t memoRuleHash = 0, memoNextHash = 0;
	if (memoEnabled) {
		v128_t h = wasm_u8x16_splat(0);
		for (uint32_t i = 0; i < 256; i += 16) {
			h = wasm_i32x4_add(wasm_i32x4_mul(h, wasm_i32x4_splat(0x01000193)), wasm_v128_load(ruleArray8 + i));
		}
		memoRuleHash = wasm_i32x4_extract_lane(h, 0) ^ (wasm_i32x4_extract_lane(h, 1) * 3) ^ (wasm_i32x4_extract_lane(h, 2) * 5) ^ (wasm_i32x4_extract_lane(h, 3) * 7);
		h = wasm_i32x4_add(wasm_i32x4_mul(wasm_v128_load(nextStateInvestigator), wasm_i32x4_splat(0x01000193)), wasm_v128_load(nextStateInvestigator + 16));
		memoNextHash = wasm_i32x4_extract_lane(h, 0) ^ (wasm_i32x4_extract_lane(h, 1) * 3) ^ (wasm_i32x4_extract_lane(h, 2) * 5) ^ (wasm_i32x4_extract_lane(h, 3) * 7);
	}
	const uint32_t numTiles = tileRows * tileCols;
	uint32_t *const memoTile = memoState + 8;
	const uint32_t memoWant = counter + 1;
	const uint32_t memoStaleBit = 0x80000000;

	if (memoEnabled) {
		// invalidate everything if this is not the generation after the last one processed, or the rule or grid changed
		if (memoState[0] != counter || memoState[1] != (uint32_t)ruleArray8 || memoState[2] != (uint32_t)nextStateInvestigator || memoState[3] != 11 || memoState[6] != memoRuleHash || memoState[7] != memoNextHash || memoState[4] != width || memoState[5] != height) {
			memset(memoTile, 0, numTiles * 2 * sizeof(*memoTile));
			memoState[1] = (uint32_t)ruleArray8;
			memoState[2] = (uint32_t)nextStateInvestigator;
			memoState[3] = 11;
			memoState[6] = memoRuleHash;
			memoState[7] = memoNextHash;
			memoState[4] = width;
			memoState[5] = height;
		}
	}

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;
	uint8_t *ruleArray = ruleArray8;

	// select the correct grid
	if (counter & 1) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
		if (altSpecified) {
			ruleArray = ruleAltArray8;
		}
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t rowIndex = 32768;

						// whether the cell to the right of the tile is inside the grid
						const uint32_t hasEast = (leftX + 16 < width);

						// check whether this tile and its neighbours have valid copies from the previous generation
						// a neighbour without a valid copy was not processed in the previous generation so was empty
						const uint32_t tileIndex = th * tileCols + (leftX >> 4);
						// only look for reuse in tiles that had some last generation, re-checking busy tiles every 8 generations
						// a neighbour processed last generation without updating its copies is marked stale so the tile can't be checked
						const uint32_t belowStamp = (th > 0) ? memoTile[(tileIndex - tileCols) << 1] : 0;
						const uint32_t aboveStamp = (th < tileRows - 1) ? memoTile[(tileIndex + tileCols) << 1] : 0;
						const uint32_t leftStamp = (leftX > 0) ? memoTile[(tileIndex - 1) << 1] : 0;
						const uint32_t rightStamp = hasEast ? memoTile[(tileIndex + 1) << 1] : 0;
						const uint32_t memoStale = memoWant | memoStaleBit;
						const uint32_t memoOK = memoEnabled && memoTile[tileIndex << 1] == memoWant && ((memoTile[(tileIndex << 1) + 1] >> 1) || (counter & 7) == 0)
							&& belowStamp != memoStale && aboveStamp != memoStale && leftStamp != memoStale && rightStamp != memoStale;
						const uint32_t belowOK = memoOK && belowStamp == memoWant;
						const uint32_t aboveOK = memoOK && aboveStamp == memoWant;
						const uint32_t leftOK = memoOK && leftStamp == memoWant;
						const uint32_t rightOK = memoOK && rightStamp == memoWant;
						uint32_t memoHits = 0;
						const uint8_t *memoInRow = memoIn + bottomY * colourGridWidth + leftX;
						const uint8_t *memoOutRow = memoOut + bottomY * colourGridWidth + leftX;

						// process each row of the tile
						const uint8_t *gridRow1 = grid + bottomY * colourGridWidth + leftX;
						uint8_t *nextRow = nextGrid + bottomY * colourGridWidth + leftX;

						for (uint32_t y = bottomY, r = 0; y < topY; y++, r++) {
							// get the rows above and below handling the grid edges
							const uint8_t *gridRow0 = (y > 0) ? gridRow1 - colourGridWidth : blankColourRow;
							const uint8_t *gridRow2 = (y < height - 1) ? gridRow1 + colourGridWidth : blankColourRow;

							// get the 16 cells in this row and the rows above and below
							const v128_t origCellsVec = wasm_v128_load(gridRow1);
							const v128_t aboveCellsVec = wasm_v128_load(gridRow0);
							const v128_t belowCellsVec = wasm_v128_load(gridRow2);

							// get the cells either side of the row
							const uint32_t westCell = leftX ? gridRow1[-1] : 0;
							const uint32_t eastCell = hasEast ? gridRow1[16] : 0;

							// check whether the neighbourhood is unchanged since the previous generation
							uint32_t memoHit = 0;
							if (memoOK) {
								const v128_t prevAboveVec = (r > 0 || belowOK) ? wasm_v128_load(memoInRow - colourGridWidth) : zeroVec;
								const v128_t prevBelowVec = (r < 15 || aboveOK) ? wasm_v128_load(memoInRow + colourGridWidth) : zeroVec;
								const v128_t prevCellsVec = wasm_v128_load(memoInRow);
								const uint32_t prevWest = leftOK ? memoInRow[-1] : 0;
								const uint32_t prevEast = rightOK ? memoInRow[16] : 0;

								const v128_t sameVec = wasm_v128_and(wasm_v128_and(wasm_i8x16_eq(aboveCellsVec, prevAboveVec), wasm_i8x16_eq(origCellsVec, prevCellsVec)), wasm_i8x16_eq(belowCellsVec, prevBelowVec));
								memoHit = wasm_i8x16_all_true(sameVec) && westCell == prevWest && eastCell == prevEast;
							}

							if (!memoHit && skipEmpty && !((westCell | eastCell) || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(aboveCellsVec, origCellsVec), belowCellsVec)))) {
								// every cell's neighbourhood is all zero so every next state is zero
								// there are no births, deaths or population and no occupancy to record
								wasm_v128_store(nextRow, zeroVec);
							} else {
								v128_t newCellsVec;

								if (memoHit) {
									// neighbourhood unchanged so the next states are the same as last time
									newCellsVec = wasm_v128_load(memoOutRow);
									wasm_v128_store(nextRow, newCellsVec);
									memoHits++;
								} else {
									// compute the next state for each of the 16 cells
									uint32_t w = westCell;
									uint32_t c = gridRow1[0];

									for (uint32_t i = 0; i < 16; i++) {
										const uint32_t e = (i < 15) ? gridRow1[i + 1] : eastCell;
										nextRow[i] = investigatorCellVN(ruleArray, nextStateInvestigator, c, gridRow0[i], w, e, gridRow2[i]);
										w = c;
										c = e;
									}

									// load new row
									newCellsVec = wasm_v128_load(nextRow);
								}

								// get original alive cells
								v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
								uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

								// get new alive cells
								v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
								uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

								// update births and deaths
								births += __builtin_popcount(newAlive & ~origAlive);
								deaths += __builtin_popcount(origAlive & ~newAlive);

								// get new alive cells in correct order
								newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
								newAlive = wasm_i8x16_bitmask(newAliveVec);

								// update population
								population += __builtin_popcount(newAlive);

								// check if any cell was alive in the source
								anyAlive |= origAlive;

								if (newAlive) {
									colOccupied |= newAlive;
									rowOccupied |= rowIndex;
								}
							}

							// next row
							rowIndex >>= 1;
							gridRow1 += colourGridWidth;
							nextRow += colourGridWidth;
							memoInRow += colourGridWidth;
							memoOutRow += colourGridWidth;
						}

						// save the number of segments reused and flag whether this tile's copies need updating at the end of the generation
						// (they can't be updated now since neighbouring tiles still need the previous generation's copies)
						if (memoEnabled) {
							memoTile[(tileIndex << 1) + 1] = (memoHits << 1) | (memoHits != 16);
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// update the private copies for the tiles processed this generation
	// this must happen before the source tiles that died are cleared
	if (memoEnabled) {
		const uint32_t memoStamp = counter + 2;
		uint32_t memoBottomY = 0;

		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *tileRow = tileGrid + th * tileGridWidth;

			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t tiles = tileRow[tw];

				while (tiles) {
					const uint32_t bit = 31 - __builtin_clz(tiles);
					tiles &= ~(1 << bit);

					const uint32_t leftX = ((tw << 4) + (15 - bit)) * xSize;
					const uint32_t tileIndex = th * tileCols + (leftX >> 4);

					// copy the input and output if any segment was not reused
					// tiles with no reuse only update their copies on the generation before they are re-checked
					const uint32_t flags = memoTile[(tileIndex << 1) + 1];
					uint32_t stamp = memoStamp;

					if ((flags >> 1) == 0 && (counter & 7) != 7) {
						// mark the copies stale
						stamp |= memoStaleBit;
					} else if (flags & 1) {
						const uint32_t offset = memoBottomY * colourGridWidth + leftX;
						const uint8_t *src = grid + offset;
						const uint8_t *dest = nextGrid + offset;
						uint8_t *mIn = memoIn + offset;
						uint8_t *mOut = memoOut + offset;

						for (uint32_t y = 0; y < ySize; y++) {
							wasm_v128_store(mIn, wasm_v128_load(src));
							wasm_v128_store(mOut, wasm_v128_load(dest));
							src += colourGridWidth;
							dest += colourGridWidth;
							mIn += colourGridWidth;
							mOut += colourGridWidth;
						}
					}

					// mark the copies as valid (or stale) for the next generation
					memoTile[tileIndex << 1] = stamp;
				}
			}

			memoBottomY += ySize;
		}

		memoState[0] = counter + 1;
	}

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}


// plain RuleTreeMoore kernel (no skip), used by the row skip kernel for busy generations
static void nextGenerationRuleTreeMoorePlain(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint32_t *const a,
	uint8_t *const b,
	const uint32_t base,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared
) {
	uint8_t n, e, s, w, c, ne, nw, se, sw;

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;
		uint32_t rightX = leftX + xSize;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t y = bottomY;
						uint32_t rowIndex = 32768;

						// process each row of the tile
						uint8_t *gridRow1 = grid + bottomY * colourGridWidth;
						uint8_t *nextRow = nextGrid + bottomY * colourGridWidth;

						while (y < topY) {
							uint8_t *gridRow0 = blankColourRow;
							uint8_t *gridRow2 = blankColourRow;

							// deal with bottom row of the grid
							if (y > 0) {
								gridRow0 = gridRow1 - colourGridWidth;
							}
							// deal with top row of the grid
							if (y < height - 1) {
								gridRow2 = gridRow1 + colourGridWidth;
							}

							// process each column in the row
							uint32_t x = leftX;

							// get original 16 cells
							v128_t origCellsVec = wasm_v128_load(gridRow1 + leftX);

							// get initial neighbours
							if (x == 0) {
								n = 0;
								c = 0;
								s = 0;
							} else {
								n = *(gridRow0 + x - 1);
								c = *(gridRow1 + x - 1);
								s = *(gridRow2 + x - 1);
							}
							ne = *(gridRow0 + x);
							e = *(gridRow1 + x);
							se = *(gridRow2 + x);

							while (x < rightX - 1) {
								// shift neighbourhood left
								nw = n;
								n = ne;
								ne = *(gridRow0 + x + 1);
								w = c;
								c = e;
								e = *(gridRow1 + x + 1);
								sw = s;
								s = se;
								se = *(gridRow2 + x + 1);

								// check for higher states
								uint8_t state = b[a[a[a[a[a[a[a[a[base + nw] + ne] + sw] + se] + n] + w] + e] + s] + c];
								*(nextRow + x) = state;

								// next column
								x++;
							}

							// handle right edge
							nw = n;
							n = ne;
							w = c;
							c = e;
							sw = s;
							s = se;
							if (x == width - 1) {
								ne = 0;
								e = 0;
								se = 0;
							} else {
								ne = *(gridRow0 + x + 1);
								e = *(gridRow1 + x + 1);
								se = *(gridRow2 + x + 1);
							}

							// get the next state
							uint8_t state = b[a[a[a[a[a[a[a[a[base + nw] + ne] + sw] + se] + n] + w] + e] + s] + c];
							*(nextRow + x) = state;

							// load new row
							v128_t newCellsVec = wasm_v128_load(nextRow + leftX);

							// get original alive cells
							v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
							uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

							// get new alive cells
							v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
							uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// get new alive cells in correct order
							newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
							newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update population
							population += __builtin_popcount(newAlive);

							// check if any cell was alive in the source
							anyAlive |= origAlive;

							if (newAlive) {
								colOccupied |= newAlive;
								rowOccupied |= rowIndex;
							}

							// next row
							y++;
							rowIndex >>= 1;
							gridRow1 += colourGridWidth;
							nextRow += colourGridWidth;
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
					rightX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
				rightX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}

EMSCRIPTEN_KEEPALIVE
// compute RuleTree rule next generation for Moore neighbourhood (row and cell level skip)
void nextGenerationRuleTreeMoore(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint32_t *const a,
	uint8_t *const b,
	const uint32_t base,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint16_t *const skipDirty,
	uint32_t *const skipState
) {
	// busy fallback: when most rows of the occupied tiles had to be computed in the last measured generation, the skip
	// bookkeeping costs more than it saves, so the plain kernel runs for skipState[6] generations; the skip state is then
	// rebuilt from scratch (skipState[0] no longer matches the counter) and the generation after the rebuild is measured again
	// skipState[6]: plain generations left, skipState[7]: current fallback length (doubles while the pattern stays busy)
	// an invalidation (skipState[0] = 0xffffffff) or a grid size change cancels a fallback in progress
	if (skipState[6] && skipState[0] != 0xffffffff && skipState[4] == width && skipState[5] == height) {
		skipState[6]--;
		nextGenerationRuleTreeMoorePlain(colourGrid, nextColourGrid, colourGridWidth, tileGrid16, nextTileGrid16, colourTileHistoryGrid,
			tileGridWidth, tileGridSize, diedGrid, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, a, b, base,
			width, height, ySize, tileRows, tileCols, blankTileRow, blankTileRowWidth, blankColourRow, counter, bottomRightSet, bottomSet,
			topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, shared);
		return;
	}
	skipState[6] = 0;


	// if the next state of a cell whose neighbourhood is entirely state 0 is 0, then any 16 cell row segment with no
	// non-zero cells in or around it can be skipped
	const uint32_t skipEmpty = (b[a[a[a[a[a[a[a[a[base]]]]]]]]] == 0);

	// change-driven tile skip
	// a cell's next state depends only on its Moore neighbourhood, so a tile whose cells and edge neighbours did not
	// change in the previous generation cannot change in this one; its cells are then already correct in the destination
	// buffer (which holds the previous generation) so nothing is written, and its bookkeeping is replayed from a cache
	// cell granularity: only the cells whose Moore neighbourhood changed are computed
	// skipDirty: 2 * tileRows * tileCols uint16, two dirty maps used alternately by counter parity; each entry is a
	// 16 bit mask of the tile's rows that may change (bit r = row r)
	// skipState: SKIP_HEADER words, then 3 words per tile (only the start is used: the last combined totals, see below), then
	// SKIP_GROUP_WORDS words per 16 tile group, then 8 words per tile (16 uint16 row alive masks), then 2 x 8 words per
	// tile (two maps by counter parity: per row a 16 bit mask of the cells that may change, bit i = column i; a dirty
	// row with an empty mask means the whole row), then 4 words per tile of tile contributions (see below)
	// header: [0] expected counter, [1] [2] [3] rule and kernel identity, [4] width, [5] height, [6] [7] busy fallback
	// to invalidate after any external change to the grid (edit, paste, reset, undo, wrap) set skipState[0] = 0xffffffff;
	// to mark cells instead, set the rows' bits in the map the next generation reads (skipDirty + (counter & 1) * tiles)
	// and clear or fill the rows' cell masks (0 or 0xffff = whole row)
	const uint32_t numTiles = tileRows * tileCols;
	// row granularity: each tile's dirty entry is a 16 bit mask of the rows that may change (bit r = row r of the tile)
	uint16_t *const dirtyCur = skipDirty + (counter & 1) * numTiles;
	uint16_t *const dirtyNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	// the 3 words per tile after the header hold the last combined totals, reused while no tile's occupancy changes:
	// [0] generations without an occupancy change (SKIP_STABLE = saved totals valid), [1] population, [2..5] bounding box,
	// then the tile grid they were made from, the next tile grid, and the column and row occupancy
	uint16_t *const lastTiles = (uint16_t *)(tileCache + 6), *const lastNext = lastTiles + tileGridSize;
	uint16_t *const lastCol = lastNext + tileGridSize, *const lastRow = lastCol + columnOccupiedWidth;
	uint32_t *const groupCache = tileCache + 3 * numTiles;
	// per tile, per row: the row's alive bits (in colOccupied order) when it was last computed
	uint16_t *const rowCache = (uint16_t *)(groupCache + tileGridSize * SKIP_GROUP_WORDS);
	// per tile, per row: a 16 bit mask of the cells (bit i = column i) that may change, in two maps used alternately;
	// a dirty row with an empty mask means the whole row (set from outside the iterator)
	uint16_t *const colMask = rowCache + numTiles * 16;
	uint16_t *const cmCur = colMask + (counter & 1) * numTiles * 16;
	uint16_t *const cmNext = colMask + ((counter & 1) ^ 1) * numTiles * 16;
	// per tile, what the tile contributed when it was last computed (an empty tile contributes nothing): population,
	// column and row occupancy, and its bits in the group's next tile set, the groups below and above, and spill flags
	// (4 words per tile after the cell masks: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words in all)
	uint32_t *const tPop = (uint32_t *)(colMask + 2 * numTiles * 16);
	uint16_t *const tCol = (uint16_t *)(tPop + numTiles), *const tRow = tCol + numTiles, *const tNext = tRow + numTiles;
	uint16_t *const tBelow = tNext + numTiles, *const tAbove = tBelow + numTiles;
	uint8_t *const tSpill = (uint8_t *)(tAbove + numTiles);

	// per row of tiles, which groups have a marked tile (bit tw = group tw), in two maps used alternately (after the tile
	// contributions: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words from the start, 4 words per tile row)
	uint64_t *const groupMarks = (uint64_t *)(tileCache + 31 * numTiles + SKIP_GROUP_WORDS * tileGridSize);
	uint64_t *const gmCur = groupMarks + (counter & 1) * tileRows;
	uint64_t *const gmNext = groupMarks + ((counter & 1) ^ 1) * tileRows;

	uint32_t fresh = 0, work8 = 0, occRows = 0;
	if (skipState[0] != counter || skipState[1] != (uint32_t)a || skipState[2] != (uint32_t)b || skipState[3] != (base | (2u << 28)) || skipState[4] != width || skipState[5] != height) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		fresh = 1;
		memset(dirtyCur, 0xff, numTiles * sizeof(*dirtyCur));
		memset(gmCur, 0xff, tileRows * sizeof(*gmCur));
		memset(gmNext, 0, tileRows * sizeof(*gmNext));
		// tiles outside the tile set are empty, so a zeroed tile cache is right for every tile not computed in this
		// generation (a stale entry would be replayed if such a tile later joined the tile set without changing)
		memset(tileCache, 0, 3 * numTiles * sizeof(*tileCache));
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		memset(rowCache, 0, numTiles * 16 * sizeof(*rowCache));
		memset(dirtyNext, 0, numTiles * sizeof(*dirtyNext));
		memset(colMask, 0, 2 * numTiles * 16 * sizeof(*colMask));
		memset(tPop, 0, 4 * numTiles * sizeof(*tPop));
		skipState[1] = (uint32_t)a;
		skipState[2] = (uint32_t)b;
		skipState[3] = (base | (2u << 28));
		skipState[4] = width;
		skipState[5] = height;
	}
	// (the current maps are cleared as they are consumed, so the next maps start empty)

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0, anyDied = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// the totals can be reused if the tile grid is the one they were made from and no tile's occupancy changes below
	// (once settled the tile grids cannot have changed so there is no need to check)
	const uint32_t settled = tileCache[0] == SKIP_SETTLED;
	const uint32_t sameTiles = settled || (tileCache[0] >= SKIP_STABLE && !memcmp(tileGrid, lastTiles, tileGridSize * sizeof(*tileGrid)));
	uint32_t occupancyChanged = 0;

	// if they cannot be reused then the totals are made in the first pass
	if (!sameTiles) {
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
	}

	// first pass: compute the cells that may change, and update the cached contributions of any tile whose occupancy changed
	uint32_t bottomY = 0;
	for (uint32_t th = 0; th < tileRows; th++) {
		uint16_t *const tileRow = tileGrid + th * tileGridWidth;
		const uint64_t marks = gmCur[th];
		gmCur[th] = 0;
		if (sameTiles) {
			// nothing to do for a row with no marked tile
			if (!marks) {
				bottomY += ySize;
				continue;
			}
		}
		uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *const diedRow = diedGrid + th * tileGridWidth;
		// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
		uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
		uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// (with an unchanged tile grid only the marked groups need looking at)
			if (sameTiles && !((marks >> tw) & 1)) continue;
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const uint16_t *const gd = dirtyCur + groupTile;
			const v128_t gdLo = wasm_v128_load(gd), gdHi = wasm_v128_load(gd + 8);
			const uint32_t gdirty = wasm_v128_any_true(wasm_v128_or(gdLo, gdHi));
			// (with an unchanged tile grid every group's cache is up to date unless one of its tiles is marked)
			if (!gdirty && sameTiles) continue;

			const uint32_t tiles = tileRow[tw];
			if (!(tiles | gdirty)) {
				// empty group
				diedRow[tw] = 0;
				continue;
			}

			// group cache: [0] valid, [1] tiles word, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
			const uint32_t cached = gc[0] && gc[1] == tiles;
			if (gdirty || (tiles && !cached)) {
				const uint32_t laneDirty = wasm_i16x8_bitmask(wasm_i16x8_ne(gdLo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(gdHi, zeroVec)) << 8);
				const uint32_t dirtyBits = __builtin_bitreverse32(laneDirty) >> 16;
				uint32_t diedTiles = 0, groupChanged = 0;
				occRows += 16 * __builtin_popcount(tiles);

				// compute each tile of the set that may change (tile bit b is lane 15 - b)
				for (uint32_t work = tiles & dirtyBits; work; work &= work - 1) {
					const int32_t bit = __builtin_ctz(work);
					const uint32_t tx = (tw << 4) + (15 - bit), leftX = tx * xSize;
					const uint32_t ti = groupTile + (15 - bit);
					const uint32_t dmask = dirtyCur[ti];
					uint16_t *const rc = rowCache + 16 * ti;
					uint16_t *const cmTile = cmCur + 16 * ti;
					uint32_t anyAlive = 0, tileChanged = 0;
	
					// compute only the dirty rows
					for (uint32_t dm2 = dmask; dm2; dm2 &= dm2 - 1) {
						const uint32_t r = __builtin_ctz(dm2);
						const uint32_t y = bottomY + r;
						const uint8_t *const r1 = grid + y * colourGridWidth + leftX;
						const uint8_t *const r0 = (y > 0) ? r1 - colourGridWidth : blankColourRow + leftX;
						const uint8_t *const r2 = (y < height - 1) ? r1 + colourGridWidth : blankColourRow + leftX;
						uint8_t *const nr = nextGrid + y * colourGridWidth + leftX;
						uint32_t cm = cmTile[r], rowChg = 0, wholeRow = 1;

						if (cm && __builtin_popcount(cm) <= 6) {
							// only the cells whose neighbourhood changed; the others already hold their value
							uint32_t flips = 0;
							work8 += 4;
							do {
								const uint32_t i = __builtin_ctz(cm);
								cm &= cm - 1;
								const uint32_t hasWest = leftX + i, hasEast = leftX + i + 1 < width;
								const int32_t iw = (int32_t)i - 1;
								const uint32_t nw = hasWest ? r0[iw] : 0, n = r0[i], ne = hasEast ? r0[i + 1] : 0;
								const uint32_t w = hasWest ? r1[iw] : 0, c = r1[i], e = hasEast ? r1[i + 1] : 0;
								const uint32_t sw = hasWest ? r2[iw] : 0, s = r2[i], se = hasEast ? r2[i + 1] : 0;
								const uint32_t v = b[a[a[a[a[a[a[a[a[base + nw] + ne] + sw] + se] + n] + w] + e] + s] + c];
								nr[i] = (uint8_t)v;
								rowChg |= (uint32_t)(v != c) << i;
								flips |= (uint32_t)(!v != !c);
							} while (cm);
							// the row's occupancy, births and deaths only need work if a cell went to or from state 0
							wholeRow = flips;
						} else {
							const v128_t origCellsVec = wasm_v128_load(r1);
							work8 += 11;
							const uint32_t hasEast = leftX + 16 < width;
							const uint32_t westAbove = leftX ? r0[-1] : 0, westCell = leftX ? r1[-1] : 0, westBelow = leftX ? r2[-1] : 0;
							const uint32_t eastAbove = hasEast ? r0[16] : 0, eastCell = hasEast ? r1[16] : 0, eastBelow = hasEast ? r2[16] : 0;
							if (skipEmpty && !((westCell | eastCell | westAbove | eastAbove | westBelow | eastBelow) || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(wasm_v128_load(r0), origCellsVec), wasm_v128_load(r2))))) {
								// every cell's neighbourhood is all zero so every next state is zero
								wasm_v128_store(nr, zeroVec);
							} else {
								// 16 independent cell computations, fully unrolled so they overlap
								uint32_t nw = westAbove, n = r0[0], w = westCell, c = r1[0], sw = westBelow, s = r2[0];
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) {
									const uint32_t ne = (i < 15) ? r0[i + 1] : eastAbove, e = (i < 15) ? r1[i + 1] : eastCell, se = (i < 15) ? r2[i + 1] : eastBelow;
									nr[i] = b[a[a[a[a[a[a[a[a[base + nw] + ne] + sw] + se] + n] + w] + e] + s] + c];
									nw = n; n = ne; w = c; c = e; sw = s; s = se;
								}
							}
							rowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), origCellsVec));
						}

						// note any change in this row of the tile
						if (rowChg) {
							// Moore: a changed cell affects the 3 x 3 block around it, so the changed columns widened by one
							// are marked in this row and the rows above and below, spilling into the neighbouring tiles
							const uint16_t spread = (uint16_t)(rowChg | (rowChg << 1) | (rowChg >> 1));
							const uint32_t west = (rowChg & 1) && tx > 0, east = (rowChg & 0x8000) && tx < tileCols - 1;
							if (r > 0 && r < 15) {
								// the three rows are in this tile
								const uint16_t rows = (uint16_t)(7u << (r - 1));
								uint16_t *const cn = cmNext + 16 * ti + r;
								dirtyNext[ti] |= rows; gmNext[th] |= 1ull << tw;
								cn[-1] |= spread; cn[0] |= spread; cn[1] |= spread;
								if (west) { dirtyNext[ti - 1] |= rows; gmNext[th] |= 1ull << ((tx - 1) >> 4); cn[-17] |= 0x8000; cn[-16] |= 0x8000; cn[-15] |= 0x8000; }
								if (east) { dirtyNext[ti + 1] |= rows; gmNext[th] |= 1ull << ((tx + 1) >> 4); cn[15] |= 1; cn[16] |= 1; cn[17] |= 1; }
							} else {
								for (int32_t dr = -1; dr <= 1; dr++) {
									int32_t rr = (int32_t)r + dr;
									uint32_t t2 = ti, th2 = th;
									if (rr < 0) { if (th == 0) continue; rr = 15; t2 = ti - tileCols; th2 = th - 1; }
									else if (rr > 15) { if (th == tileRows - 1) continue; rr = 0; t2 = ti + tileCols; th2 = th + 1; }
									dirtyNext[t2] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << tw; cmNext[16 * t2 + rr] |= spread;
									if (west) { dirtyNext[t2 - 1] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << ((tx - 1) >> 4); cmNext[16 * (t2 - 1) + rr] |= 0x8000; }
									if (east) { dirtyNext[t2 + 1] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << ((tx + 1) >> 4); cmNext[16 * (t2 + 1) + rr] |= 1; }
								}
							}
						}

						if (wholeRow) {
							// get original and new alive cells
							const uint32_t origAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(r1), zeroVec));
							const uint32_t newAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), zeroVec));
							// cached in column occupied order
							const uint32_t newOcc = __builtin_bitreverse32(newAlive) >> 16;

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// does the tile's occupancy change?
							tileChanged |= (origAlive ^ newAlive) | (newOcc ^ rc[r]);
							rc[r] = (uint16_t)newOcc;

							// check if any cell was alive in the source (rows without a change of occupancy cannot decide this)
							anyAlive |= origAlive;
						}
					}

					// consumed: clear this tile's marks in the current maps
					dirtyCur[ti] = 0;
					wasm_v128_store(cmTile, zeroVec);
					wasm_v128_store(cmTile + 8, zeroVec);

					if (tileChanged) {
						uint32_t nextTiles = 0, belowNextTiles = 0, aboveNextTiles = 0, gSpill = 0;
						uint32_t colOccupied = 0, rowOccupied = 0, neighbours = 0, tilePop = 0;
						groupChanged = 1;
						// the tile's bookkeeping from its 16 cached rows
						{
							const v128_t lo = wasm_v128_load(rc), hi = wasm_v128_load(rc + 8);
							const v128_t pc = wasm_i8x16_add(wasm_i8x16_popcnt(lo), wasm_i8x16_popcnt(hi));
							const v128_t p32 = wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(pc));
							tilePop = wasm_u32x4_extract_lane(p32, 0) + wasm_u32x4_extract_lane(p32, 1) + wasm_u32x4_extract_lane(p32, 2) + wasm_u32x4_extract_lane(p32, 3);
							const v128_t o = wasm_v128_or(lo, hi);
							uint64_t o64 = wasm_u64x2_extract_lane(o, 0) | wasm_u64x2_extract_lane(o, 1);
							o64 |= o64 >> 32; o64 |= o64 >> 16;
							colOccupied = (uint32_t)o64 & 0xffff;
							const uint32_t occ = wasm_i16x8_bitmask(wasm_i16x8_ne(lo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(hi, zeroVec)) << 8);
							rowOccupied = __builtin_bitreverse32(occ) >> 16;
						}

						tPop[ti] = tilePop;
						// the tile's column and row occupied cells
						tCol[ti] = (uint16_t)colOccupied;
						tRow[ti] = (uint16_t)rowOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// the tile's contribution to the group's next tile sets
						tNext[ti] = (uint16_t)nextTiles;
						tBelow[ti] = (uint16_t)belowNextTiles;
						tAbove[ti] = (uint16_t)aboveNextTiles;
						tSpill[ti] = (uint8_t)gSpill;
					}
				}

				// drop marks on tiles of the group outside the tile set (they are not computed)
				for (uint32_t out = dirtyBits & ~tiles; out; out &= out - 1) {
					const uint32_t t2 = groupTile + (15 - __builtin_ctz(out));
					dirtyCur[t2] = 0; wasm_v128_store(cmCur + 16 * t2, zeroVec); wasm_v128_store(cmCur + 16 * t2 + 8, zeroVec);
				}

				if (groupChanged || (tiles && !cached)) {
					occupancyChanged = 1;
					// combine the contributions of the tiles in the set (lane k is tile bit 15 - k)
					const v128_t tilesVec = wasm_i16x8_splat((int16_t)tiles);
					const v128_t laneLo = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(32768, 16384, 8192, 4096, 2048, 1024, 512, 256)), zeroVec);
					const v128_t laneHi = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(128, 64, 32, 16, 8, 4, 2, 1)), zeroVec);
					#define LV_OR16(arr) ({ const v128_t o_ = wasm_v128_or(wasm_v128_and(wasm_v128_load((arr) + groupTile), laneLo), wasm_v128_and(wasm_v128_load((arr) + groupTile + 8), laneHi)); \
						const v128_t o2_ = wasm_v128_or(o_, wasm_i32x4_shuffle(o_, o_, 2, 3, 0, 1)); const v128_t o3_ = wasm_v128_or(o2_, wasm_i32x4_shuffle(o2_, o2_, 1, 0, 3, 2)); \
						(uint32_t)(wasm_u16x8_extract_lane(o3_, 0) | wasm_u16x8_extract_lane(o3_, 1)); })
					const uint32_t nextTiles = LV_OR16(tNext), belowNextTiles = LV_OR16(tBelow), aboveNextTiles = LV_OR16(tAbove), gRow = LV_OR16(tRow);
					#undef LV_OR16
					const v128_t gColLo = wasm_v128_and(wasm_v128_load(tCol + groupTile), laneLo), gColHi = wasm_v128_and(wasm_v128_load(tCol + groupTile + 8), laneHi);
					uint32_t gPop, gSpill;
					{
						const v128_t m0 = wasm_i32x4_extend_low_i16x8(laneLo), m1 = wasm_i32x4_extend_high_i16x8(laneLo), m2 = wasm_i32x4_extend_low_i16x8(laneHi), m3 = wasm_i32x4_extend_high_i16x8(laneHi);
						v128_t p = wasm_i32x4_add(wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile), m0), wasm_v128_and(wasm_v128_load(tPop + groupTile + 4), m1)),
							wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile + 8), m2), wasm_v128_and(wasm_v128_load(tPop + groupTile + 12), m3)));
						p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 2, 3, 0, 1)); p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 1, 0, 3, 2));
						gPop = wasm_u32x4_extract_lane(p, 0);
						v128_t sp = wasm_v128_and(wasm_v128_load(tSpill + groupTile), wasm_i8x16_narrow_i16x8(laneLo, laneHi));
						sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 2, 3, 0, 1)); sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 1, 0, 3, 2));
						const uint32_t s4 = wasm_u32x4_extract_lane(sp, 0);
						gSpill = (s4 | (s4 >> 8) | (s4 >> 16) | (s4 >> 24)) & 0xff;
					}

					gc[0] = 1; gc[1] = tiles; gc[2] = gPop; gc[3] = gRow; gc[4] = nextTiles; gc[5] = belowNextTiles;
					gc[6] = aboveNextTiles; gc[7] = gSpill; gc[8] = diedTiles;
					wasm_v128_store(gc + 9, gColLo); wasm_v128_store(gc + 13, gColHi);
				}
			}

			// add the group to the totals
			if (!sameTiles) {
				if (tiles) anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
				else diedRow[tw] = 0;
			}
		}

		// next tile rows
		bottomY += ySize;
	}

	if (!sameTiles) {
		// the totals were made in the first pass
	} else if (!occupancyChanged) {
		// every tile contributes what it did last time: so do the totals (and no tile died)
		if (!settled) {
			memcpy(nextTileGrid, lastNext, tileGridSize * sizeof(*nextTileGrid));
			memset(diedGrid, 0, tileGridSize * sizeof(*diedGrid));
		}
		memcpy(columnOccupied16, lastCol, columnOccupiedWidth * sizeof(*columnOccupied16));
		memcpy(rowOccupied16, lastRow, rowOccupiedWidth * sizeof(*rowOccupied16));
		population = tileCache[1];
	} else {
		// second pass: combine the cached contributions of every group
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *const tileRow = tileGrid + th * tileGridWidth;
			uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
			uint16_t *const diedRow = diedGrid + th * tileGridWidth;
			// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
			uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
			uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
				if (!tileRow[tw]) { diedRow[tw] = 0; continue; }
				anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
			}
		}
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died (if any did)
	if (anyDied) {
		clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);
	}

	// set the history tile grid to the colour tile grid (once settled it already includes both)
	if (!settled || occupancyChanged) {
		uint32_t y = 0;
		for (; y + 8 <= tileGridSize; y += 8) {
			wasm_v128_store(colourTileHistoryGrid + y, wasm_v128_or(wasm_v128_load(colourTileHistoryGrid + y), wasm_v128_or(wasm_v128_load(tileGrid + y), wasm_v128_load(nextTileGrid + y))));
		}
		for (; y < tileGridSize; y++) colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// decide whether to fall back to the plain kernel (never on a rebuild generation, where every row is computed):
	// work8 is the measured cost of the rows computed, in eighths of a plain kernel row (4 for a row with a few cells to
	// compute, 11 for a whole row), so fall back when it is more than the plain kernel's cost, which is every occupied row
	if (!fresh) {
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			// only the groups that were not skipped have been counted so far: count them all
			occRows = 0;
			for (uint32_t i = 0; i < tileGridSize; i++) occRows += 16 * __builtin_popcount(tileGrid[i]);
		}
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			skipState[7] = skipState[7] ? (skipState[7] < SKIP_BUSY_MAX ? skipState[7] * 2 : SKIP_BUSY_MAX) : SKIP_BUSY_START;
			skipState[6] = skipState[7];
		} else {
			skipState[7] = 0;
		}
	}

	// return data to JS
	skipState[0] = counter + 1;

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	if (sameTiles && !occupancyChanged) {
		for (uint32_t i = 0; i < 4; i++) shared[i] = tileCache[2 + i];
		if (tileCache[0] < SKIP_SETTLED) tileCache[0]++;
	} else {
		(void) updateBoundingBoxSIMD(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
		// save the totals once occupancy has been stable for a few generations: while it keeps changing they would not be
		// reused, and saving them would cost more than it gains
		tileCache[0] = occupancyChanged ? 0 : (tileCache[0] < SKIP_STABLE ? tileCache[0] + 1 : SKIP_STABLE);
		if (tileCache[0] == SKIP_STABLE) {
			tileCache[1] = population;
			for (uint32_t i = 0; i < 4; i++) tileCache[2 + i] = shared[i];
			memcpy(lastTiles, tileGrid, tileGridSize * sizeof(*lastTiles));
			memcpy(lastNext, nextTileGrid, tileGridSize * sizeof(*lastNext));
			memcpy(lastCol, columnOccupied16, columnOccupiedWidth * sizeof(*lastCol));
			memcpy(lastRow, rowOccupied16, rowOccupiedWidth * sizeof(*lastRow));
		}
	}
}


// plain RuleLoaderMooreLookup1 kernel (no skip), used by the row skip kernel for busy generations
static void nextGenerationRuleLoaderMooreLookup1Plain(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared
) {
	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// switch buffers each generation
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t y = bottomY;
						uint32_t rowIndex = 32768;

						// get pointers to the current source row, the row above and row below
						uint8_t *gridRow1 = grid + y * colourGridWidth;
						v128_t origCellsVec = wasm_v128_load(gridRow1 + leftX);

						uint8_t *gridRow0 = y ? gridRow1 - colourGridWidth : blankColourRow;
						v128_t aboveCellsVec = y ? wasm_v128_load(gridRow0 + leftX) : zeroVec;

						uint8_t *gridRow2 = gridRow1 + colourGridWidth;
						v128_t belowCellsVec = wasm_v128_load(gridRow2 + leftX);

						// combine the three rows with shifts since we can fit 3 x 1 bits in the 8 bit lane
						v128_t combinedVec = wasm_v128_or(aboveCellsVec, wasm_i8x16_shl(origCellsVec, 1));
						combinedVec = wasm_v128_or(combinedVec, wasm_i8x16_shl(belowCellsVec, 2));

						// get pointer to destintation row
						uint8_t *nextRow = nextGrid + y * colourGridWidth;

						// process each row of the tile
						while (y < topY) {
							// process each column in the row
							uint32_t index;

							// process each cell along the tile row
							uint8_t ne = wasm_u8x16_extract_lane(combinedVec, 1);
							uint8_t n = wasm_u8x16_extract_lane(combinedVec, 0);

							if (leftX == 0) {
								// handle left edge of grid
								index = (n << 3) | (ne << 6);
							} else {
								index = gridRow0[leftX - 1] | (gridRow1[leftX - 1] << 1) | (gridRow2[leftX - 1] << 2) | (n << 3) | (ne << 6);
							}
							const uint8_t state0 = lookup[index];

							// process middle lanes
							ne = wasm_u8x16_extract_lane(combinedVec, 2);
							index = (index >> 3) | (ne << 6);
							const uint8_t state1 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 3);
							index = (index >> 3) | (ne << 6);
							const uint8_t state2 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 4);
							index = (index >> 3) | (ne << 6);
							const uint8_t state3 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 5);
							index = (index >> 3) | (ne << 6);
							const uint8_t state4 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 6);
							index = (index >> 3) | (ne << 6);
							const uint8_t state5 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 7);
							index = (index >> 3) | (ne << 6);
							const uint8_t state6 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 8);
							index = (index >> 3) | (ne << 6);
							const uint8_t state7 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 9);
							index = (index >> 3) | (ne << 6);
							const uint8_t state8 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 10);
							index = (index >> 3) | (ne << 6);
							const uint8_t state9 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 11);
							index = (index >> 3) | (ne << 6);
							const uint8_t state10 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 12);
							index = (index >> 3) | (ne << 6);
							const uint8_t state11 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 13);
							index = (index >> 3) | (ne << 6);
							const uint8_t state12 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 14);
							index = (index >> 3) | (ne << 6);
							const uint8_t state13 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 15);
							index = (index >> 3) | (ne << 6);
							const uint8_t state14 = lookup[index];

							// handle right edge
							uint8_t e, se;
							if (leftX + 15 == width - 1) {
								ne = 0;
								e = 0;
								se = 0;
							} else {
								ne = *(gridRow0 + leftX + 16);
								e = *(gridRow1 + leftX + 16);
								se = *(gridRow2 + leftX + 16);
							}
							index = (index >> 3) | (ne << 6) | (e << 7) | (se << 8);
							const uint8_t state15 = lookup[index];

							// write the new cells
							v128_t writeVec = wasm_u8x16_make(state0, state1, state2, state3, state4, state5, state6, state7,
								state8, state9, state10, state11, state12, state13, state14, state15);
							wasm_v128_store(nextRow + leftX, writeVec);

							// load new row
							v128_t newCellsVec = wasm_v128_load(nextRow + leftX);

							// get original alive cells
							v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
							uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

							// get new alive cells
							v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
							uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// get new alive cells in correct order
							newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
							newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update population
							population += __builtin_popcount(newAlive);

							// check if any cell was alive in the source
							anyAlive |= origAlive;

							if (newAlive) {
								colOccupied |= newAlive;
								rowOccupied |= rowIndex;
							}

							// next row
							y++;
							rowIndex >>= 1;

							// move the three source rows up
							aboveCellsVec = origCellsVec;
							origCellsVec = belowCellsVec;
							gridRow0 = gridRow1;
							gridRow1 += colourGridWidth;

							// handle bottom of grid
							gridRow2 = (y < height - 1) ? gridRow1 + colourGridWidth : blankColourRow;
							belowCellsVec = (y < height - 1) ? wasm_v128_load(gridRow2 + leftX) : zeroVec;

							combinedVec = wasm_v128_or(aboveCellsVec, wasm_i8x16_shl(origCellsVec, 1));
							combinedVec = wasm_v128_or(combinedVec, wasm_i8x16_shl(belowCellsVec, 2));

							// next destination row
							nextRow += colourGridWidth;
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}

EMSCRIPTEN_KEEPALIVE
// compute RuleLoader lookup (1 bit states) next generation for Moore neighbourhood (row and cell level skip)
void nextGenerationRuleLoaderMooreLookup1(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint16_t *const skipDirty,
	uint32_t *const skipState
) {
	// busy fallback: when most rows of the occupied tiles had to be computed in the last measured generation, the skip
	// bookkeeping costs more than it saves, so the plain kernel runs for skipState[6] generations; the skip state is then
	// rebuilt from scratch (skipState[0] no longer matches the counter) and the generation after the rebuild is measured again
	// skipState[6]: plain generations left, skipState[7]: current fallback length (doubles while the pattern stays busy)
	// an invalidation (skipState[0] = 0xffffffff) or a grid size change cancels a fallback in progress
	if (skipState[6] && skipState[0] != 0xffffffff && skipState[4] == width && skipState[5] == height) {
		skipState[6]--;
		nextGenerationRuleLoaderMooreLookup1Plain(colourGrid, nextColourGrid, colourGridWidth, tileGrid16, nextTileGrid16, colourTileHistoryGrid,
			tileGridWidth, tileGridSize, diedGrid, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, lookup,
			width, height, ySize, tileRows, tileCols, blankTileRow, blankTileRowWidth, blankColourRow, counter, bottomRightSet, bottomSet,
			topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, shared);
		return;
	}
	skipState[6] = 0;


	// if the next state of a cell whose neighbourhood is entirely state 0 is 0, then any 16 cell row segment with no
	// non-zero cells in or around it can be skipped
	const uint32_t skipEmpty = (lookup[0] == 0);

	// change-driven tile skip
	// a cell's next state depends only on its Moore neighbourhood, so a tile whose cells and edge neighbours did not
	// change in the previous generation cannot change in this one; its cells are then already correct in the destination
	// buffer (which holds the previous generation) so nothing is written, and its bookkeeping is replayed from a cache
	// cell granularity: only the cells whose Moore neighbourhood changed are computed
	// skipDirty: 2 * tileRows * tileCols uint16, two dirty maps used alternately by counter parity; each entry is a
	// 16 bit mask of the tile's rows that may change (bit r = row r)
	// skipState: SKIP_HEADER words, then 3 words per tile (only the start is used: the last combined totals, see below), then
	// SKIP_GROUP_WORDS words per 16 tile group, then 8 words per tile (16 uint16 row alive masks), then 2 x 8 words per
	// tile (two maps by counter parity: per row a 16 bit mask of the cells that may change, bit i = column i; a dirty
	// row with an empty mask means the whole row), then 4 words per tile of tile contributions (see below)
	// header: [0] expected counter, [1] [2] [3] rule and kernel identity, [4] width, [5] height, [6] [7] busy fallback
	// to invalidate after any external change to the grid (edit, paste, reset, undo, wrap) set skipState[0] = 0xffffffff;
	// to mark cells instead, set the rows' bits in the map the next generation reads (skipDirty + (counter & 1) * tiles)
	// and clear or fill the rows' cell masks (0 or 0xffff = whole row)
	const uint32_t numTiles = tileRows * tileCols;
	// row granularity: each tile's dirty entry is a 16 bit mask of the rows that may change (bit r = row r of the tile)
	uint16_t *const dirtyCur = skipDirty + (counter & 1) * numTiles;
	uint16_t *const dirtyNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	// the 3 words per tile after the header hold the last combined totals, reused while no tile's occupancy changes:
	// [0] generations without an occupancy change (SKIP_STABLE = saved totals valid), [1] population, [2..5] bounding box,
	// then the tile grid they were made from, the next tile grid, and the column and row occupancy
	uint16_t *const lastTiles = (uint16_t *)(tileCache + 6), *const lastNext = lastTiles + tileGridSize;
	uint16_t *const lastCol = lastNext + tileGridSize, *const lastRow = lastCol + columnOccupiedWidth;
	uint32_t *const groupCache = tileCache + 3 * numTiles;
	// per tile, per row: the row's alive bits (in colOccupied order) when it was last computed
	uint16_t *const rowCache = (uint16_t *)(groupCache + tileGridSize * SKIP_GROUP_WORDS);
	// per tile, per row: a 16 bit mask of the cells (bit i = column i) that may change, in two maps used alternately;
	// a dirty row with an empty mask means the whole row (set from outside the iterator)
	uint16_t *const colMask = rowCache + numTiles * 16;
	uint16_t *const cmCur = colMask + (counter & 1) * numTiles * 16;
	uint16_t *const cmNext = colMask + ((counter & 1) ^ 1) * numTiles * 16;
	// per tile, what the tile contributed when it was last computed (an empty tile contributes nothing): population,
	// column and row occupancy, and its bits in the group's next tile set, the groups below and above, and spill flags
	// (4 words per tile after the cell masks: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words in all)
	uint32_t *const tPop = (uint32_t *)(colMask + 2 * numTiles * 16);
	uint16_t *const tCol = (uint16_t *)(tPop + numTiles), *const tRow = tCol + numTiles, *const tNext = tRow + numTiles;
	uint16_t *const tBelow = tNext + numTiles, *const tAbove = tBelow + numTiles;
	uint8_t *const tSpill = (uint8_t *)(tAbove + numTiles);

	// per row of tiles, which groups have a marked tile (bit tw = group tw), in two maps used alternately (after the tile
	// contributions: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words from the start, 4 words per tile row)
	uint64_t *const groupMarks = (uint64_t *)(tileCache + 31 * numTiles + SKIP_GROUP_WORDS * tileGridSize);
	uint64_t *const gmCur = groupMarks + (counter & 1) * tileRows;
	uint64_t *const gmNext = groupMarks + ((counter & 1) ^ 1) * tileRows;

	uint32_t fresh = 0, work8 = 0, occRows = 0;
	if (skipState[0] != counter || skipState[1] != (uint32_t)lookup || skipState[2] != 21u || skipState[3] != 0u || skipState[4] != width || skipState[5] != height) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		fresh = 1;
		memset(dirtyCur, 0xff, numTiles * sizeof(*dirtyCur));
		memset(gmCur, 0xff, tileRows * sizeof(*gmCur));
		memset(gmNext, 0, tileRows * sizeof(*gmNext));
		// tiles outside the tile set are empty, so a zeroed tile cache is right for every tile not computed in this
		// generation (a stale entry would be replayed if such a tile later joined the tile set without changing)
		memset(tileCache, 0, 3 * numTiles * sizeof(*tileCache));
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		memset(rowCache, 0, numTiles * 16 * sizeof(*rowCache));
		memset(dirtyNext, 0, numTiles * sizeof(*dirtyNext));
		memset(colMask, 0, 2 * numTiles * 16 * sizeof(*colMask));
		memset(tPop, 0, 4 * numTiles * sizeof(*tPop));
		skipState[1] = (uint32_t)lookup;
		skipState[2] = 21u;
		skipState[3] = 0u;
		skipState[4] = width;
		skipState[5] = height;
	}
	// (the current maps are cleared as they are consumed, so the next maps start empty)

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0, anyDied = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// the totals can be reused if the tile grid is the one they were made from and no tile's occupancy changes below
	// (once settled the tile grids cannot have changed so there is no need to check)
	const uint32_t settled = tileCache[0] == SKIP_SETTLED;
	const uint32_t sameTiles = settled || (tileCache[0] >= SKIP_STABLE && !memcmp(tileGrid, lastTiles, tileGridSize * sizeof(*tileGrid)));
	uint32_t occupancyChanged = 0;

	// if they cannot be reused then the totals are made in the first pass
	if (!sameTiles) {
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
	}

	// first pass: compute the cells that may change, and update the cached contributions of any tile whose occupancy changed
	uint32_t bottomY = 0;
	for (uint32_t th = 0; th < tileRows; th++) {
		uint16_t *const tileRow = tileGrid + th * tileGridWidth;
		const uint64_t marks = gmCur[th];
		gmCur[th] = 0;
		if (sameTiles) {
			// nothing to do for a row with no marked tile
			if (!marks) {
				bottomY += ySize;
				continue;
			}
		}
		uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *const diedRow = diedGrid + th * tileGridWidth;
		// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
		uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
		uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// (with an unchanged tile grid only the marked groups need looking at)
			if (sameTiles && !((marks >> tw) & 1)) continue;
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const uint16_t *const gd = dirtyCur + groupTile;
			const v128_t gdLo = wasm_v128_load(gd), gdHi = wasm_v128_load(gd + 8);
			const uint32_t gdirty = wasm_v128_any_true(wasm_v128_or(gdLo, gdHi));
			// (with an unchanged tile grid every group's cache is up to date unless one of its tiles is marked)
			if (!gdirty && sameTiles) continue;

			const uint32_t tiles = tileRow[tw];
			if (!(tiles | gdirty)) {
				// empty group
				diedRow[tw] = 0;
				continue;
			}

			// group cache: [0] valid, [1] tiles word, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
			const uint32_t cached = gc[0] && gc[1] == tiles;
			if (gdirty || (tiles && !cached)) {
				const uint32_t laneDirty = wasm_i16x8_bitmask(wasm_i16x8_ne(gdLo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(gdHi, zeroVec)) << 8);
				const uint32_t dirtyBits = __builtin_bitreverse32(laneDirty) >> 16;
				uint32_t diedTiles = 0, groupChanged = 0;
				occRows += 16 * __builtin_popcount(tiles);

				// compute each tile of the set that may change (tile bit b is lane 15 - b)
				for (uint32_t work = tiles & dirtyBits; work; work &= work - 1) {
					const int32_t bit = __builtin_ctz(work);
					const uint32_t tx = (tw << 4) + (15 - bit), leftX = tx * xSize;
					const uint32_t ti = groupTile + (15 - bit);
					const uint32_t dmask = dirtyCur[ti];
					uint16_t *const rc = rowCache + 16 * ti;
					uint16_t *const cmTile = cmCur + 16 * ti;
					uint32_t anyAlive = 0, tileChanged = 0;
	
					// compute only the dirty rows
					for (uint32_t dm2 = dmask; dm2; dm2 &= dm2 - 1) {
						const uint32_t r = __builtin_ctz(dm2);
						const uint32_t y = bottomY + r;
						const uint8_t *const r1 = grid + y * colourGridWidth + leftX;
						const uint8_t *const r0 = (y > 0) ? r1 - colourGridWidth : blankColourRow + leftX;
						// (the row below the last row of the grid is the blank row)
						const uint8_t *const r2 = (y < height - 1) ? r1 + colourGridWidth : blankColourRow + leftX;
						uint8_t *const nr = nextGrid + y * colourGridWidth + leftX;
						uint32_t cm = cmTile[r], rowChg = 0, wholeRow = 1;

						if (cm && __builtin_popcount(cm) <= 6) {
							// only the cells whose neighbourhood changed; the others already hold their value
							uint32_t flips = 0;
							work8 += 10;
							do {
								const uint32_t i = __builtin_ctz(cm);
								cm &= cm - 1;
								const uint32_t hasWest = leftX + i, hasEast = leftX + i + 1 < width;
								const int32_t iw = (int32_t)i - 1;
								const uint32_t nw = hasWest ? r0[iw] : 0, n = r0[i], ne = hasEast ? r0[i + 1] : 0;
								const uint32_t w = hasWest ? r1[iw] : 0, c = r1[i], e = hasEast ? r1[i + 1] : 0;
								const uint32_t sw = hasWest ? r2[iw] : 0, s = r2[i], se = hasEast ? r2[i + 1] : 0;
								const uint32_t v = lookup[(nw | (w << 1) | (sw << 2)) | ((n | (c << 1) | (s << 2)) << 3) | ((ne | (e << 1) | (se << 2)) << 6)];
								nr[i] = (uint8_t)v;
								rowChg |= (uint32_t)(v != c) << i;
								flips |= (uint32_t)(!v != !c);
							} while (cm);
							// the row's occupancy, births and deaths only need work if a cell went to or from state 0
							wholeRow = flips;
						} else {
							const v128_t origCellsVec = wasm_v128_load(r1);
							work8 += 17;
							const uint32_t hasEast = leftX + 16 < width;
							const uint32_t westAbove = leftX ? r0[-1] : 0, westCell = leftX ? r1[-1] : 0, westBelow = leftX ? r2[-1] : 0;
							const uint32_t eastAbove = hasEast ? r0[16] : 0, eastCell = hasEast ? r1[16] : 0, eastBelow = hasEast ? r2[16] : 0;
							if (skipEmpty && !((westCell | eastCell | westAbove | eastAbove | westBelow | eastBelow) || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(wasm_v128_load(r0), origCellsVec), wasm_v128_load(r2))))) {
								// every cell's neighbourhood is all zero so every next state is zero
								wasm_v128_store(nr, zeroVec);
							} else {
								// pack each column (above | centre << 1 | below << 2) and slide a three column index
								// along the row, as the plain kernel does
								uint32_t col[18];
								col[0] = westAbove | (westCell << 1) | (westBelow << 2);
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) col[i + 1] = r0[i] | (r1[i] << 1) | (r2[i] << 2);
								col[17] = eastAbove | (eastCell << 1) | (eastBelow << 2);
								uint32_t index = col[0] | (col[1] << 3);
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) {
									index |= col[i + 2] << 6;
									nr[i] = lookup[index];
									index >>= 3;
								}
							}
							rowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), origCellsVec));
						}

						// note any change in this row of the tile
						if (rowChg) {
							// Moore: a changed cell affects the 3 x 3 block around it, so the changed columns widened by one
							// are marked in this row and the rows above and below, spilling into the neighbouring tiles
							const uint16_t spread = (uint16_t)(rowChg | (rowChg << 1) | (rowChg >> 1));
							const uint32_t west = (rowChg & 1) && tx > 0, east = (rowChg & 0x8000) && tx < tileCols - 1;
							if (r > 0 && r < 15) {
								// the three rows are in this tile
								const uint16_t rows = (uint16_t)(7u << (r - 1));
								uint16_t *const cn = cmNext + 16 * ti + r;
								dirtyNext[ti] |= rows; gmNext[th] |= 1ull << tw;
								cn[-1] |= spread; cn[0] |= spread; cn[1] |= spread;
								if (west) { dirtyNext[ti - 1] |= rows; gmNext[th] |= 1ull << ((tx - 1) >> 4); cn[-17] |= 0x8000; cn[-16] |= 0x8000; cn[-15] |= 0x8000; }
								if (east) { dirtyNext[ti + 1] |= rows; gmNext[th] |= 1ull << ((tx + 1) >> 4); cn[15] |= 1; cn[16] |= 1; cn[17] |= 1; }
							} else {
								for (int32_t dr = -1; dr <= 1; dr++) {
									int32_t rr = (int32_t)r + dr;
									uint32_t t2 = ti, th2 = th;
									if (rr < 0) { if (th == 0) continue; rr = 15; t2 = ti - tileCols; th2 = th - 1; }
									else if (rr > 15) { if (th == tileRows - 1) continue; rr = 0; t2 = ti + tileCols; th2 = th + 1; }
									dirtyNext[t2] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << tw; cmNext[16 * t2 + rr] |= spread;
									if (west) { dirtyNext[t2 - 1] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << ((tx - 1) >> 4); cmNext[16 * (t2 - 1) + rr] |= 0x8000; }
									if (east) { dirtyNext[t2 + 1] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << ((tx + 1) >> 4); cmNext[16 * (t2 + 1) + rr] |= 1; }
								}
							}
						}

						if (wholeRow) {
							// get original and new alive cells
							const uint32_t origAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(r1), zeroVec));
							const uint32_t newAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), zeroVec));
							// cached in column occupied order
							const uint32_t newOcc = __builtin_bitreverse32(newAlive) >> 16;

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// does the tile's occupancy change?
							tileChanged |= (origAlive ^ newAlive) | (newOcc ^ rc[r]);
							rc[r] = (uint16_t)newOcc;

							// check if any cell was alive in the source (rows without a change of occupancy cannot decide this)
							anyAlive |= origAlive;
						}
					}

					// consumed: clear this tile's marks in the current maps
					dirtyCur[ti] = 0;
					wasm_v128_store(cmTile, zeroVec);
					wasm_v128_store(cmTile + 8, zeroVec);

					if (tileChanged) {
						uint32_t nextTiles = 0, belowNextTiles = 0, aboveNextTiles = 0, gSpill = 0;
						uint32_t colOccupied = 0, rowOccupied = 0, neighbours = 0, tilePop = 0;
						groupChanged = 1;
						// the tile's bookkeeping from its 16 cached rows
						{
							const v128_t lo = wasm_v128_load(rc), hi = wasm_v128_load(rc + 8);
							const v128_t pc = wasm_i8x16_add(wasm_i8x16_popcnt(lo), wasm_i8x16_popcnt(hi));
							const v128_t p32 = wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(pc));
							tilePop = wasm_u32x4_extract_lane(p32, 0) + wasm_u32x4_extract_lane(p32, 1) + wasm_u32x4_extract_lane(p32, 2) + wasm_u32x4_extract_lane(p32, 3);
							const v128_t o = wasm_v128_or(lo, hi);
							uint64_t o64 = wasm_u64x2_extract_lane(o, 0) | wasm_u64x2_extract_lane(o, 1);
							o64 |= o64 >> 32; o64 |= o64 >> 16;
							colOccupied = (uint32_t)o64 & 0xffff;
							const uint32_t occ = wasm_i16x8_bitmask(wasm_i16x8_ne(lo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(hi, zeroVec)) << 8);
							rowOccupied = __builtin_bitreverse32(occ) >> 16;
						}

						tPop[ti] = tilePop;
						// the tile's column and row occupied cells
						tCol[ti] = (uint16_t)colOccupied;
						tRow[ti] = (uint16_t)rowOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// the tile's contribution to the group's next tile sets
						tNext[ti] = (uint16_t)nextTiles;
						tBelow[ti] = (uint16_t)belowNextTiles;
						tAbove[ti] = (uint16_t)aboveNextTiles;
						tSpill[ti] = (uint8_t)gSpill;
					}
				}

				// drop marks on tiles of the group outside the tile set (they are not computed)
				for (uint32_t out = dirtyBits & ~tiles; out; out &= out - 1) {
					const uint32_t t2 = groupTile + (15 - __builtin_ctz(out));
					dirtyCur[t2] = 0; wasm_v128_store(cmCur + 16 * t2, zeroVec); wasm_v128_store(cmCur + 16 * t2 + 8, zeroVec);
				}

				if (groupChanged || (tiles && !cached)) {
					occupancyChanged = 1;
					// combine the contributions of the tiles in the set (lane k is tile bit 15 - k)
					const v128_t tilesVec = wasm_i16x8_splat((int16_t)tiles);
					const v128_t laneLo = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(32768, 16384, 8192, 4096, 2048, 1024, 512, 256)), zeroVec);
					const v128_t laneHi = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(128, 64, 32, 16, 8, 4, 2, 1)), zeroVec);
					#define LV_OR16(arr) ({ const v128_t o_ = wasm_v128_or(wasm_v128_and(wasm_v128_load((arr) + groupTile), laneLo), wasm_v128_and(wasm_v128_load((arr) + groupTile + 8), laneHi)); \
						const v128_t o2_ = wasm_v128_or(o_, wasm_i32x4_shuffle(o_, o_, 2, 3, 0, 1)); const v128_t o3_ = wasm_v128_or(o2_, wasm_i32x4_shuffle(o2_, o2_, 1, 0, 3, 2)); \
						(uint32_t)(wasm_u16x8_extract_lane(o3_, 0) | wasm_u16x8_extract_lane(o3_, 1)); })
					const uint32_t nextTiles = LV_OR16(tNext), belowNextTiles = LV_OR16(tBelow), aboveNextTiles = LV_OR16(tAbove), gRow = LV_OR16(tRow);
					#undef LV_OR16
					const v128_t gColLo = wasm_v128_and(wasm_v128_load(tCol + groupTile), laneLo), gColHi = wasm_v128_and(wasm_v128_load(tCol + groupTile + 8), laneHi);
					uint32_t gPop, gSpill;
					{
						const v128_t m0 = wasm_i32x4_extend_low_i16x8(laneLo), m1 = wasm_i32x4_extend_high_i16x8(laneLo), m2 = wasm_i32x4_extend_low_i16x8(laneHi), m3 = wasm_i32x4_extend_high_i16x8(laneHi);
						v128_t p = wasm_i32x4_add(wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile), m0), wasm_v128_and(wasm_v128_load(tPop + groupTile + 4), m1)),
							wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile + 8), m2), wasm_v128_and(wasm_v128_load(tPop + groupTile + 12), m3)));
						p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 2, 3, 0, 1)); p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 1, 0, 3, 2));
						gPop = wasm_u32x4_extract_lane(p, 0);
						v128_t sp = wasm_v128_and(wasm_v128_load(tSpill + groupTile), wasm_i8x16_narrow_i16x8(laneLo, laneHi));
						sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 2, 3, 0, 1)); sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 1, 0, 3, 2));
						const uint32_t s4 = wasm_u32x4_extract_lane(sp, 0);
						gSpill = (s4 | (s4 >> 8) | (s4 >> 16) | (s4 >> 24)) & 0xff;
					}

					gc[0] = 1; gc[1] = tiles; gc[2] = gPop; gc[3] = gRow; gc[4] = nextTiles; gc[5] = belowNextTiles;
					gc[6] = aboveNextTiles; gc[7] = gSpill; gc[8] = diedTiles;
					wasm_v128_store(gc + 9, gColLo); wasm_v128_store(gc + 13, gColHi);
				}
			}

			// add the group to the totals
			if (!sameTiles) {
				if (tiles) anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
				else diedRow[tw] = 0;
			}
		}

		// next tile rows
		bottomY += ySize;
	}

	if (!sameTiles) {
		// the totals were made in the first pass
	} else if (!occupancyChanged) {
		// every tile contributes what it did last time: so do the totals (and no tile died)
		if (!settled) {
			memcpy(nextTileGrid, lastNext, tileGridSize * sizeof(*nextTileGrid));
			memset(diedGrid, 0, tileGridSize * sizeof(*diedGrid));
		}
		memcpy(columnOccupied16, lastCol, columnOccupiedWidth * sizeof(*columnOccupied16));
		memcpy(rowOccupied16, lastRow, rowOccupiedWidth * sizeof(*rowOccupied16));
		population = tileCache[1];
	} else {
		// second pass: combine the cached contributions of every group
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *const tileRow = tileGrid + th * tileGridWidth;
			uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
			uint16_t *const diedRow = diedGrid + th * tileGridWidth;
			// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
			uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
			uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
				if (!tileRow[tw]) { diedRow[tw] = 0; continue; }
				anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
			}
		}
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died (if any did)
	if (anyDied) {
		clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);
	}

	// set the history tile grid to the colour tile grid (once settled it already includes both)
	if (!settled || occupancyChanged) {
		uint32_t y = 0;
		for (; y + 8 <= tileGridSize; y += 8) {
			wasm_v128_store(colourTileHistoryGrid + y, wasm_v128_or(wasm_v128_load(colourTileHistoryGrid + y), wasm_v128_or(wasm_v128_load(tileGrid + y), wasm_v128_load(nextTileGrid + y))));
		}
		for (; y < tileGridSize; y++) colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// decide whether to fall back to the plain kernel (never on a rebuild generation, where every row is computed):
	// work8 is the measured cost of the rows computed, in eighths of a plain kernel row (10 for a row with a few cells to
	// compute, 17 for a whole row), so fall back when it is more than the plain kernel's cost, which is every occupied row
	if (!fresh) {
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			// only the groups that were not skipped have been counted so far: count them all
			occRows = 0;
			for (uint32_t i = 0; i < tileGridSize; i++) occRows += 16 * __builtin_popcount(tileGrid[i]);
		}
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			skipState[7] = skipState[7] ? (skipState[7] < SKIP_BUSY_MAX ? skipState[7] * 2 : SKIP_BUSY_MAX) : SKIP_BUSY_START;
			skipState[6] = skipState[7];
		} else {
			skipState[7] = 0;
		}
	}

	// return data to JS
	skipState[0] = counter + 1;

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	if (sameTiles && !occupancyChanged) {
		for (uint32_t i = 0; i < 4; i++) shared[i] = tileCache[2 + i];
		if (tileCache[0] < SKIP_SETTLED) tileCache[0]++;
	} else {
		(void) updateBoundingBoxSIMD(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
		// save the totals once occupancy has been stable for a few generations: while it keeps changing they would not be
		// reused, and saving them would cost more than it gains
		tileCache[0] = occupancyChanged ? 0 : (tileCache[0] < SKIP_STABLE ? tileCache[0] + 1 : SKIP_STABLE);
		if (tileCache[0] == SKIP_STABLE) {
			tileCache[1] = population;
			for (uint32_t i = 0; i < 4; i++) tileCache[2 + i] = shared[i];
			memcpy(lastTiles, tileGrid, tileGridSize * sizeof(*lastTiles));
			memcpy(lastNext, nextTileGrid, tileGridSize * sizeof(*lastNext));
			memcpy(lastCol, columnOccupied16, columnOccupiedWidth * sizeof(*lastCol));
			memcpy(lastRow, rowOccupied16, rowOccupiedWidth * sizeof(*lastRow));
		}
	}
}


// plain RuleLoaderMooreLookup2 kernel (no skip), used by the row skip kernel for busy generations
static void nextGenerationRuleLoaderMooreLookup2Plain(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared
) {
	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// switch buffers each generation
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t y = bottomY;
						uint32_t rowIndex = 32768;

						// get pointers to the current source row, the row above and row below
						uint8_t *gridRow1 = grid + y * colourGridWidth;
						v128_t origCellsVec = wasm_v128_load(gridRow1 + leftX);

						uint8_t *gridRow0 = y ? gridRow1 - colourGridWidth : blankColourRow;
						v128_t aboveCellsVec = y ? wasm_v128_load(gridRow0 + leftX) : zeroVec;

						uint8_t *gridRow2 = gridRow1 + colourGridWidth;
						v128_t belowCellsVec = wasm_v128_load(gridRow2 + leftX);

						// combine the three rows with shifts since we can fit 3 x 2 bits in the 8 bit lane
						v128_t combinedVec = wasm_v128_or(aboveCellsVec, wasm_i8x16_shl(origCellsVec, 2));
						combinedVec = wasm_v128_or(combinedVec, wasm_i8x16_shl(belowCellsVec, 4));

						// get pointer to destintation row
						uint8_t *nextRow = nextGrid + y * colourGridWidth;

						// process each row of the tile
						while (y < topY) {
							// process each column in the row
							uint32_t index;

							// process each cell along the tile row
							uint8_t ne = wasm_u8x16_extract_lane(combinedVec, 1);
							uint8_t n = wasm_u8x16_extract_lane(combinedVec, 0);

							if (leftX == 0) {
								// handle left edge of grid
								index = (n << 6) | (ne << 12);
							} else {
								index = gridRow0[leftX - 1] | (gridRow1[leftX - 1] << 2) | (gridRow2[leftX - 1] << 4) | (n << 6) | (ne << 12);
							}
							const uint8_t state0 = lookup[index];

							// process middle lanes
							ne = wasm_u8x16_extract_lane(combinedVec, 2);
							index = (index >> 6) | (ne << 12);
							const uint8_t state1 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 3);
							index = (index >> 6) | (ne << 12);
							const uint8_t state2 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 4);
							index = (index >> 6) | (ne << 12);
							const uint8_t state3 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 5);
							index = (index >> 6) | (ne << 12);
							const uint8_t state4 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 6);
							index = (index >> 6) | (ne << 12);
							const uint8_t state5 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 7);
							index = (index >> 6) | (ne << 12);
							const uint8_t state6 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 8);
							index = (index >> 6) | (ne << 12);
							const uint8_t state7 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 9);
							index = (index >> 6) | (ne << 12);
							const uint8_t state8 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 10);
							index = (index >> 6) | (ne << 12);
							const uint8_t state9 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 11);
							index = (index >> 6) | (ne << 12);
							const uint8_t state10 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 12);
							index = (index >> 6) | (ne << 12);
							const uint8_t state11 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 13);
							index = (index >> 6) | (ne << 12);
							const uint8_t state12 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 14);
							index = (index >> 6) | (ne << 12);
							const uint8_t state13 = lookup[index];

							ne = wasm_u8x16_extract_lane(combinedVec, 15);
							index = (index >> 6) | (ne << 12);
							const uint8_t state14 = lookup[index];

							// handle right edge
							uint8_t e, se;
							if (leftX + 15 == width - 1) {
								ne = 0;
								e = 0;
								se = 0;
							} else {
								ne = *(gridRow0 + leftX + 16);
								e = *(gridRow1 + leftX + 16);
								se = *(gridRow2 + leftX + 16);
							}
							index = (index >> 6) | (ne << 12) | (e << 14) | (se << 16);
							const uint8_t state15 = lookup[index];

							// write the new cells
							v128_t writeVec = wasm_u8x16_make(state0, state1, state2, state3, state4, state5, state6, state7,
								state8, state9, state10, state11, state12, state13, state14, state15);
							wasm_v128_store(nextRow + leftX, writeVec);

							// load new row
							v128_t newCellsVec = wasm_v128_load(nextRow + leftX);

							// get original alive cells
							v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
							uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

							// get new alive cells
							v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
							uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// get new alive cells in correct order
							newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
							newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update population
							population += __builtin_popcount(newAlive);

							// check if any cell was alive in the source
							anyAlive |= origAlive;

							if (newAlive) {
								colOccupied |= newAlive;
								rowOccupied |= rowIndex;
							}

							// next row
							y++;
							rowIndex >>= 1;

							// move the three source rows up
							aboveCellsVec = origCellsVec;
							origCellsVec = belowCellsVec;
							gridRow0 = gridRow1;
							gridRow1 += colourGridWidth;

							// handle bottom of grid
							gridRow2 = (y < height - 1) ? gridRow1 + colourGridWidth : blankColourRow;
							belowCellsVec = (y < height - 1) ? wasm_v128_load(gridRow2 + leftX) : zeroVec;

							combinedVec = wasm_v128_or(aboveCellsVec, wasm_i8x16_shl(origCellsVec, 2));
							combinedVec = wasm_v128_or(combinedVec, wasm_i8x16_shl(belowCellsVec, 4));

							// next destination row
							nextRow += colourGridWidth;
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}

EMSCRIPTEN_KEEPALIVE
// compute RuleLoader lookup (2 bit states) next generation for Moore neighbourhood (row and cell level skip)
void nextGenerationRuleLoaderMooreLookup2(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint16_t *const skipDirty,
	uint32_t *const skipState
) {
	// busy fallback: when most rows of the occupied tiles had to be computed in the last measured generation, the skip
	// bookkeeping costs more than it saves, so the plain kernel runs for skipState[6] generations; the skip state is then
	// rebuilt from scratch (skipState[0] no longer matches the counter) and the generation after the rebuild is measured again
	// skipState[6]: plain generations left, skipState[7]: current fallback length (doubles while the pattern stays busy)
	// an invalidation (skipState[0] = 0xffffffff) or a grid size change cancels a fallback in progress
	if (skipState[6] && skipState[0] != 0xffffffff && skipState[4] == width && skipState[5] == height) {
		skipState[6]--;
		nextGenerationRuleLoaderMooreLookup2Plain(colourGrid, nextColourGrid, colourGridWidth, tileGrid16, nextTileGrid16, colourTileHistoryGrid,
			tileGridWidth, tileGridSize, diedGrid, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, lookup,
			width, height, ySize, tileRows, tileCols, blankTileRow, blankTileRowWidth, blankColourRow, counter, bottomRightSet, bottomSet,
			topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, shared);
		return;
	}
	skipState[6] = 0;


	// if the next state of a cell whose neighbourhood is entirely state 0 is 0, then any 16 cell row segment with no
	// non-zero cells in or around it can be skipped
	const uint32_t skipEmpty = (lookup[0] == 0);

	// change-driven tile skip
	// a cell's next state depends only on its Moore neighbourhood, so a tile whose cells and edge neighbours did not
	// change in the previous generation cannot change in this one; its cells are then already correct in the destination
	// buffer (which holds the previous generation) so nothing is written, and its bookkeeping is replayed from a cache
	// cell granularity: only the cells whose Moore neighbourhood changed are computed
	// skipDirty: 2 * tileRows * tileCols uint16, two dirty maps used alternately by counter parity; each entry is a
	// 16 bit mask of the tile's rows that may change (bit r = row r)
	// skipState: SKIP_HEADER words, then 3 words per tile (only the start is used: the last combined totals, see below), then
	// SKIP_GROUP_WORDS words per 16 tile group, then 8 words per tile (16 uint16 row alive masks), then 2 x 8 words per
	// tile (two maps by counter parity: per row a 16 bit mask of the cells that may change, bit i = column i; a dirty
	// row with an empty mask means the whole row), then 4 words per tile of tile contributions (see below)
	// header: [0] expected counter, [1] [2] [3] rule and kernel identity, [4] width, [5] height, [6] [7] busy fallback
	// to invalidate after any external change to the grid (edit, paste, reset, undo, wrap) set skipState[0] = 0xffffffff;
	// to mark cells instead, set the rows' bits in the map the next generation reads (skipDirty + (counter & 1) * tiles)
	// and clear or fill the rows' cell masks (0 or 0xffff = whole row)
	const uint32_t numTiles = tileRows * tileCols;
	// row granularity: each tile's dirty entry is a 16 bit mask of the rows that may change (bit r = row r of the tile)
	uint16_t *const dirtyCur = skipDirty + (counter & 1) * numTiles;
	uint16_t *const dirtyNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	// the 3 words per tile after the header hold the last combined totals, reused while no tile's occupancy changes:
	// [0] generations without an occupancy change (SKIP_STABLE = saved totals valid), [1] population, [2..5] bounding box,
	// then the tile grid they were made from, the next tile grid, and the column and row occupancy
	uint16_t *const lastTiles = (uint16_t *)(tileCache + 6), *const lastNext = lastTiles + tileGridSize;
	uint16_t *const lastCol = lastNext + tileGridSize, *const lastRow = lastCol + columnOccupiedWidth;
	uint32_t *const groupCache = tileCache + 3 * numTiles;
	// per tile, per row: the row's alive bits (in colOccupied order) when it was last computed
	uint16_t *const rowCache = (uint16_t *)(groupCache + tileGridSize * SKIP_GROUP_WORDS);
	// per tile, per row: a 16 bit mask of the cells (bit i = column i) that may change, in two maps used alternately;
	// a dirty row with an empty mask means the whole row (set from outside the iterator)
	uint16_t *const colMask = rowCache + numTiles * 16;
	uint16_t *const cmCur = colMask + (counter & 1) * numTiles * 16;
	uint16_t *const cmNext = colMask + ((counter & 1) ^ 1) * numTiles * 16;
	// per tile, what the tile contributed when it was last computed (an empty tile contributes nothing): population,
	// column and row occupancy, and its bits in the group's next tile set, the groups below and above, and spill flags
	// (4 words per tile after the cell masks: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words in all)
	uint32_t *const tPop = (uint32_t *)(colMask + 2 * numTiles * 16);
	uint16_t *const tCol = (uint16_t *)(tPop + numTiles), *const tRow = tCol + numTiles, *const tNext = tRow + numTiles;
	uint16_t *const tBelow = tNext + numTiles, *const tAbove = tBelow + numTiles;
	uint8_t *const tSpill = (uint8_t *)(tAbove + numTiles);

	// per row of tiles, which groups have a marked tile (bit tw = group tw), in two maps used alternately (after the tile
	// contributions: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words from the start, 4 words per tile row)
	uint64_t *const groupMarks = (uint64_t *)(tileCache + 31 * numTiles + SKIP_GROUP_WORDS * tileGridSize);
	uint64_t *const gmCur = groupMarks + (counter & 1) * tileRows;
	uint64_t *const gmNext = groupMarks + ((counter & 1) ^ 1) * tileRows;

	uint32_t fresh = 0, work8 = 0, occRows = 0;
	if (skipState[0] != counter || skipState[1] != (uint32_t)lookup || skipState[2] != 22u || skipState[3] != 0u || skipState[4] != width || skipState[5] != height) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		fresh = 1;
		memset(dirtyCur, 0xff, numTiles * sizeof(*dirtyCur));
		memset(gmCur, 0xff, tileRows * sizeof(*gmCur));
		memset(gmNext, 0, tileRows * sizeof(*gmNext));
		// tiles outside the tile set are empty, so a zeroed tile cache is right for every tile not computed in this
		// generation (a stale entry would be replayed if such a tile later joined the tile set without changing)
		memset(tileCache, 0, 3 * numTiles * sizeof(*tileCache));
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		memset(rowCache, 0, numTiles * 16 * sizeof(*rowCache));
		memset(dirtyNext, 0, numTiles * sizeof(*dirtyNext));
		memset(colMask, 0, 2 * numTiles * 16 * sizeof(*colMask));
		memset(tPop, 0, 4 * numTiles * sizeof(*tPop));
		skipState[1] = (uint32_t)lookup;
		skipState[2] = 22u;
		skipState[3] = 0u;
		skipState[4] = width;
		skipState[5] = height;
	}
	// (the current maps are cleared as they are consumed, so the next maps start empty)

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0, anyDied = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// the totals can be reused if the tile grid is the one they were made from and no tile's occupancy changes below
	// (once settled the tile grids cannot have changed so there is no need to check)
	const uint32_t settled = tileCache[0] == SKIP_SETTLED;
	const uint32_t sameTiles = settled || (tileCache[0] >= SKIP_STABLE && !memcmp(tileGrid, lastTiles, tileGridSize * sizeof(*tileGrid)));
	uint32_t occupancyChanged = 0;

	// if they cannot be reused then the totals are made in the first pass
	if (!sameTiles) {
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
	}

	// first pass: compute the cells that may change, and update the cached contributions of any tile whose occupancy changed
	uint32_t bottomY = 0;
	for (uint32_t th = 0; th < tileRows; th++) {
		uint16_t *const tileRow = tileGrid + th * tileGridWidth;
		const uint64_t marks = gmCur[th];
		gmCur[th] = 0;
		if (sameTiles) {
			// nothing to do for a row with no marked tile
			if (!marks) {
				bottomY += ySize;
				continue;
			}
		}
		uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *const diedRow = diedGrid + th * tileGridWidth;
		// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
		uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
		uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// (with an unchanged tile grid only the marked groups need looking at)
			if (sameTiles && !((marks >> tw) & 1)) continue;
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const uint16_t *const gd = dirtyCur + groupTile;
			const v128_t gdLo = wasm_v128_load(gd), gdHi = wasm_v128_load(gd + 8);
			const uint32_t gdirty = wasm_v128_any_true(wasm_v128_or(gdLo, gdHi));
			// (with an unchanged tile grid every group's cache is up to date unless one of its tiles is marked)
			if (!gdirty && sameTiles) continue;

			const uint32_t tiles = tileRow[tw];
			if (!(tiles | gdirty)) {
				// empty group
				diedRow[tw] = 0;
				continue;
			}

			// group cache: [0] valid, [1] tiles word, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
			const uint32_t cached = gc[0] && gc[1] == tiles;
			if (gdirty || (tiles && !cached)) {
				const uint32_t laneDirty = wasm_i16x8_bitmask(wasm_i16x8_ne(gdLo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(gdHi, zeroVec)) << 8);
				const uint32_t dirtyBits = __builtin_bitreverse32(laneDirty) >> 16;
				uint32_t diedTiles = 0, groupChanged = 0;
				occRows += 16 * __builtin_popcount(tiles);

				// compute each tile of the set that may change (tile bit b is lane 15 - b)
				for (uint32_t work = tiles & dirtyBits; work; work &= work - 1) {
					const int32_t bit = __builtin_ctz(work);
					const uint32_t tx = (tw << 4) + (15 - bit), leftX = tx * xSize;
					const uint32_t ti = groupTile + (15 - bit);
					const uint32_t dmask = dirtyCur[ti];
					uint16_t *const rc = rowCache + 16 * ti;
					uint16_t *const cmTile = cmCur + 16 * ti;
					uint32_t anyAlive = 0, tileChanged = 0;
	
					// compute only the dirty rows
					for (uint32_t dm2 = dmask; dm2; dm2 &= dm2 - 1) {
						const uint32_t r = __builtin_ctz(dm2);
						const uint32_t y = bottomY + r;
						const uint8_t *const r1 = grid + y * colourGridWidth + leftX;
						const uint8_t *const r0 = (y > 0) ? r1 - colourGridWidth : blankColourRow + leftX;
						// (the row below the last row of the grid is the blank row)
						const uint8_t *const r2 = (y < height - 1) ? r1 + colourGridWidth : blankColourRow + leftX;
						uint8_t *const nr = nextGrid + y * colourGridWidth + leftX;
						uint32_t cm = cmTile[r], rowChg = 0, wholeRow = 1;

						if (cm && __builtin_popcount(cm) <= 6) {
							// only the cells whose neighbourhood changed; the others already hold their value
							uint32_t flips = 0;
							work8 += 10;
							do {
								const uint32_t i = __builtin_ctz(cm);
								cm &= cm - 1;
								const uint32_t hasWest = leftX + i, hasEast = leftX + i + 1 < width;
								const int32_t iw = (int32_t)i - 1;
								const uint32_t nw = hasWest ? r0[iw] : 0, n = r0[i], ne = hasEast ? r0[i + 1] : 0;
								const uint32_t w = hasWest ? r1[iw] : 0, c = r1[i], e = hasEast ? r1[i + 1] : 0;
								const uint32_t sw = hasWest ? r2[iw] : 0, s = r2[i], se = hasEast ? r2[i + 1] : 0;
								const uint32_t v = lookup[(nw | (w << 2) | (sw << 4)) | ((n | (c << 2) | (s << 4)) << 6) | ((ne | (e << 2) | (se << 4)) << 12)];
								nr[i] = (uint8_t)v;
								rowChg |= (uint32_t)(v != c) << i;
								flips |= (uint32_t)(!v != !c);
							} while (cm);
							// the row's occupancy, births and deaths only need work if a cell went to or from state 0
							wholeRow = flips;
						} else {
							const v128_t origCellsVec = wasm_v128_load(r1);
							work8 += 17;
							const uint32_t hasEast = leftX + 16 < width;
							const uint32_t westAbove = leftX ? r0[-1] : 0, westCell = leftX ? r1[-1] : 0, westBelow = leftX ? r2[-1] : 0;
							const uint32_t eastAbove = hasEast ? r0[16] : 0, eastCell = hasEast ? r1[16] : 0, eastBelow = hasEast ? r2[16] : 0;
							if (skipEmpty && !((westCell | eastCell | westAbove | eastAbove | westBelow | eastBelow) || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(wasm_v128_load(r0), origCellsVec), wasm_v128_load(r2))))) {
								// every cell's neighbourhood is all zero so every next state is zero
								wasm_v128_store(nr, zeroVec);
							} else {
								// pack each column (above | centre << 2 | below << 4) and slide a three column index
								// along the row, as the plain kernel does
								uint32_t col[18];
								col[0] = westAbove | (westCell << 2) | (westBelow << 4);
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) col[i + 1] = r0[i] | (r1[i] << 2) | (r2[i] << 4);
								col[17] = eastAbove | (eastCell << 2) | (eastBelow << 4);
								uint32_t index = col[0] | (col[1] << 6);
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) {
									index |= col[i + 2] << 12;
									nr[i] = lookup[index];
									index >>= 6;
								}
							}
							rowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), origCellsVec));
						}

						// note any change in this row of the tile
						if (rowChg) {
							// Moore: a changed cell affects the 3 x 3 block around it, so the changed columns widened by one
							// are marked in this row and the rows above and below, spilling into the neighbouring tiles
							const uint16_t spread = (uint16_t)(rowChg | (rowChg << 1) | (rowChg >> 1));
							const uint32_t west = (rowChg & 1) && tx > 0, east = (rowChg & 0x8000) && tx < tileCols - 1;
							if (r > 0 && r < 15) {
								// the three rows are in this tile
								const uint16_t rows = (uint16_t)(7u << (r - 1));
								uint16_t *const cn = cmNext + 16 * ti + r;
								dirtyNext[ti] |= rows; gmNext[th] |= 1ull << tw;
								cn[-1] |= spread; cn[0] |= spread; cn[1] |= spread;
								if (west) { dirtyNext[ti - 1] |= rows; gmNext[th] |= 1ull << ((tx - 1) >> 4); cn[-17] |= 0x8000; cn[-16] |= 0x8000; cn[-15] |= 0x8000; }
								if (east) { dirtyNext[ti + 1] |= rows; gmNext[th] |= 1ull << ((tx + 1) >> 4); cn[15] |= 1; cn[16] |= 1; cn[17] |= 1; }
							} else {
								for (int32_t dr = -1; dr <= 1; dr++) {
									int32_t rr = (int32_t)r + dr;
									uint32_t t2 = ti, th2 = th;
									if (rr < 0) { if (th == 0) continue; rr = 15; t2 = ti - tileCols; th2 = th - 1; }
									else if (rr > 15) { if (th == tileRows - 1) continue; rr = 0; t2 = ti + tileCols; th2 = th + 1; }
									dirtyNext[t2] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << tw; cmNext[16 * t2 + rr] |= spread;
									if (west) { dirtyNext[t2 - 1] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << ((tx - 1) >> 4); cmNext[16 * (t2 - 1) + rr] |= 0x8000; }
									if (east) { dirtyNext[t2 + 1] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << ((tx + 1) >> 4); cmNext[16 * (t2 + 1) + rr] |= 1; }
								}
							}
						}

						if (wholeRow) {
							// get original and new alive cells
							const uint32_t origAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(r1), zeroVec));
							const uint32_t newAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), zeroVec));
							// cached in column occupied order
							const uint32_t newOcc = __builtin_bitreverse32(newAlive) >> 16;

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// does the tile's occupancy change?
							tileChanged |= (origAlive ^ newAlive) | (newOcc ^ rc[r]);
							rc[r] = (uint16_t)newOcc;

							// check if any cell was alive in the source (rows without a change of occupancy cannot decide this)
							anyAlive |= origAlive;
						}
					}

					// consumed: clear this tile's marks in the current maps
					dirtyCur[ti] = 0;
					wasm_v128_store(cmTile, zeroVec);
					wasm_v128_store(cmTile + 8, zeroVec);

					if (tileChanged) {
						uint32_t nextTiles = 0, belowNextTiles = 0, aboveNextTiles = 0, gSpill = 0;
						uint32_t colOccupied = 0, rowOccupied = 0, neighbours = 0, tilePop = 0;
						groupChanged = 1;
						// the tile's bookkeeping from its 16 cached rows
						{
							const v128_t lo = wasm_v128_load(rc), hi = wasm_v128_load(rc + 8);
							const v128_t pc = wasm_i8x16_add(wasm_i8x16_popcnt(lo), wasm_i8x16_popcnt(hi));
							const v128_t p32 = wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(pc));
							tilePop = wasm_u32x4_extract_lane(p32, 0) + wasm_u32x4_extract_lane(p32, 1) + wasm_u32x4_extract_lane(p32, 2) + wasm_u32x4_extract_lane(p32, 3);
							const v128_t o = wasm_v128_or(lo, hi);
							uint64_t o64 = wasm_u64x2_extract_lane(o, 0) | wasm_u64x2_extract_lane(o, 1);
							o64 |= o64 >> 32; o64 |= o64 >> 16;
							colOccupied = (uint32_t)o64 & 0xffff;
							const uint32_t occ = wasm_i16x8_bitmask(wasm_i16x8_ne(lo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(hi, zeroVec)) << 8);
							rowOccupied = __builtin_bitreverse32(occ) >> 16;
						}

						tPop[ti] = tilePop;
						// the tile's column and row occupied cells
						tCol[ti] = (uint16_t)colOccupied;
						tRow[ti] = (uint16_t)rowOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// the tile's contribution to the group's next tile sets
						tNext[ti] = (uint16_t)nextTiles;
						tBelow[ti] = (uint16_t)belowNextTiles;
						tAbove[ti] = (uint16_t)aboveNextTiles;
						tSpill[ti] = (uint8_t)gSpill;
					}
				}

				// drop marks on tiles of the group outside the tile set (they are not computed)
				for (uint32_t out = dirtyBits & ~tiles; out; out &= out - 1) {
					const uint32_t t2 = groupTile + (15 - __builtin_ctz(out));
					dirtyCur[t2] = 0; wasm_v128_store(cmCur + 16 * t2, zeroVec); wasm_v128_store(cmCur + 16 * t2 + 8, zeroVec);
				}

				if (groupChanged || (tiles && !cached)) {
					occupancyChanged = 1;
					// combine the contributions of the tiles in the set (lane k is tile bit 15 - k)
					const v128_t tilesVec = wasm_i16x8_splat((int16_t)tiles);
					const v128_t laneLo = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(32768, 16384, 8192, 4096, 2048, 1024, 512, 256)), zeroVec);
					const v128_t laneHi = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(128, 64, 32, 16, 8, 4, 2, 1)), zeroVec);
					#define LV_OR16(arr) ({ const v128_t o_ = wasm_v128_or(wasm_v128_and(wasm_v128_load((arr) + groupTile), laneLo), wasm_v128_and(wasm_v128_load((arr) + groupTile + 8), laneHi)); \
						const v128_t o2_ = wasm_v128_or(o_, wasm_i32x4_shuffle(o_, o_, 2, 3, 0, 1)); const v128_t o3_ = wasm_v128_or(o2_, wasm_i32x4_shuffle(o2_, o2_, 1, 0, 3, 2)); \
						(uint32_t)(wasm_u16x8_extract_lane(o3_, 0) | wasm_u16x8_extract_lane(o3_, 1)); })
					const uint32_t nextTiles = LV_OR16(tNext), belowNextTiles = LV_OR16(tBelow), aboveNextTiles = LV_OR16(tAbove), gRow = LV_OR16(tRow);
					#undef LV_OR16
					const v128_t gColLo = wasm_v128_and(wasm_v128_load(tCol + groupTile), laneLo), gColHi = wasm_v128_and(wasm_v128_load(tCol + groupTile + 8), laneHi);
					uint32_t gPop, gSpill;
					{
						const v128_t m0 = wasm_i32x4_extend_low_i16x8(laneLo), m1 = wasm_i32x4_extend_high_i16x8(laneLo), m2 = wasm_i32x4_extend_low_i16x8(laneHi), m3 = wasm_i32x4_extend_high_i16x8(laneHi);
						v128_t p = wasm_i32x4_add(wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile), m0), wasm_v128_and(wasm_v128_load(tPop + groupTile + 4), m1)),
							wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile + 8), m2), wasm_v128_and(wasm_v128_load(tPop + groupTile + 12), m3)));
						p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 2, 3, 0, 1)); p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 1, 0, 3, 2));
						gPop = wasm_u32x4_extract_lane(p, 0);
						v128_t sp = wasm_v128_and(wasm_v128_load(tSpill + groupTile), wasm_i8x16_narrow_i16x8(laneLo, laneHi));
						sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 2, 3, 0, 1)); sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 1, 0, 3, 2));
						const uint32_t s4 = wasm_u32x4_extract_lane(sp, 0);
						gSpill = (s4 | (s4 >> 8) | (s4 >> 16) | (s4 >> 24)) & 0xff;
					}

					gc[0] = 1; gc[1] = tiles; gc[2] = gPop; gc[3] = gRow; gc[4] = nextTiles; gc[5] = belowNextTiles;
					gc[6] = aboveNextTiles; gc[7] = gSpill; gc[8] = diedTiles;
					wasm_v128_store(gc + 9, gColLo); wasm_v128_store(gc + 13, gColHi);
				}
			}

			// add the group to the totals
			if (!sameTiles) {
				if (tiles) anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
				else diedRow[tw] = 0;
			}
		}

		// next tile rows
		bottomY += ySize;
	}

	if (!sameTiles) {
		// the totals were made in the first pass
	} else if (!occupancyChanged) {
		// every tile contributes what it did last time: so do the totals (and no tile died)
		if (!settled) {
			memcpy(nextTileGrid, lastNext, tileGridSize * sizeof(*nextTileGrid));
			memset(diedGrid, 0, tileGridSize * sizeof(*diedGrid));
		}
		memcpy(columnOccupied16, lastCol, columnOccupiedWidth * sizeof(*columnOccupied16));
		memcpy(rowOccupied16, lastRow, rowOccupiedWidth * sizeof(*rowOccupied16));
		population = tileCache[1];
	} else {
		// second pass: combine the cached contributions of every group
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *const tileRow = tileGrid + th * tileGridWidth;
			uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
			uint16_t *const diedRow = diedGrid + th * tileGridWidth;
			// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
			uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
			uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
				if (!tileRow[tw]) { diedRow[tw] = 0; continue; }
				anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
			}
		}
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died (if any did)
	if (anyDied) {
		clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);
	}

	// set the history tile grid to the colour tile grid (once settled it already includes both)
	if (!settled || occupancyChanged) {
		uint32_t y = 0;
		for (; y + 8 <= tileGridSize; y += 8) {
			wasm_v128_store(colourTileHistoryGrid + y, wasm_v128_or(wasm_v128_load(colourTileHistoryGrid + y), wasm_v128_or(wasm_v128_load(tileGrid + y), wasm_v128_load(nextTileGrid + y))));
		}
		for (; y < tileGridSize; y++) colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// decide whether to fall back to the plain kernel (never on a rebuild generation, where every row is computed):
	// work8 is the measured cost of the rows computed, in eighths of a plain kernel row (10 for a row with a few cells to
	// compute, 17 for a whole row), so fall back when it is more than the plain kernel's cost, which is every occupied row
	if (!fresh) {
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			// only the groups that were not skipped have been counted so far: count them all
			occRows = 0;
			for (uint32_t i = 0; i < tileGridSize; i++) occRows += 16 * __builtin_popcount(tileGrid[i]);
		}
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			skipState[7] = skipState[7] ? (skipState[7] < SKIP_BUSY_MAX ? skipState[7] * 2 : SKIP_BUSY_MAX) : SKIP_BUSY_START;
			skipState[6] = skipState[7];
		} else {
			skipState[7] = 0;
		}
	}

	// return data to JS
	skipState[0] = counter + 1;

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	if (sameTiles && !occupancyChanged) {
		for (uint32_t i = 0; i < 4; i++) shared[i] = tileCache[2 + i];
		if (tileCache[0] < SKIP_SETTLED) tileCache[0]++;
	} else {
		(void) updateBoundingBoxSIMD(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
		// save the totals once occupancy has been stable for a few generations: while it keeps changing they would not be
		// reused, and saving them would cost more than it gains
		tileCache[0] = occupancyChanged ? 0 : (tileCache[0] < SKIP_STABLE ? tileCache[0] + 1 : SKIP_STABLE);
		if (tileCache[0] == SKIP_STABLE) {
			tileCache[1] = population;
			for (uint32_t i = 0; i < 4; i++) tileCache[2 + i] = shared[i];
			memcpy(lastTiles, tileGrid, tileGridSize * sizeof(*lastTiles));
			memcpy(lastNext, nextTileGrid, tileGridSize * sizeof(*lastNext));
			memcpy(lastCol, columnOccupied16, columnOccupiedWidth * sizeof(*lastCol));
			memcpy(lastRow, rowOccupied16, rowOccupiedWidth * sizeof(*lastRow));
		}
	}
}


// plain RuleLoaderMooreLookup3 kernel (no skip), used by the row skip kernel for busy generations
static void nextGenerationRuleLoaderMooreLookup3Plain(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared
) {
	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// switch buffers each generation
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t y = bottomY;
						uint32_t rowIndex = 32768;

						// get pointers to the current source row, the row above and row below
						uint8_t *gridRow1 = grid + y * colourGridWidth;
						v128_t origCellsVec = wasm_v128_load(gridRow1 + leftX);

						uint8_t *gridRow0 = y ? gridRow1 - colourGridWidth : blankColourRow;
						v128_t aboveCellsVec = y ? wasm_v128_load(gridRow0 + leftX) : zeroVec;

						uint8_t *gridRow2 = gridRow1 + colourGridWidth;
						v128_t belowCellsVec = wasm_v128_load(gridRow2 + leftX);

						// combine the middle and bottom row with a shift since we can fit 2 x 3 bits in the 8 bit lane
						v128_t botTwoVec = wasm_v128_or(origCellsVec, wasm_i8x16_shl(belowCellsVec, 3));

						// get pointer to destintation row
						uint8_t *nextRow = nextGrid + y * colourGridWidth;

						// process each row of the tile
						while (y < topY) {
							// process each column in the row
							uint32_t index;

							// process each cell along the tile row
							uint8_t ne = wasm_u8x16_extract_lane(aboveCellsVec, 1);
							uint8_t e = wasm_u8x16_extract_lane(botTwoVec, 1);
							uint8_t n = wasm_u8x16_extract_lane(aboveCellsVec, 0);
							uint8_t c = wasm_u8x16_extract_lane(botTwoVec, 0);

							if (leftX == 0) {
								// handle left edge of grid
								index = (n << 9) | (c << 12) | (ne << 18) | (e << 21);
							} else {
								index = gridRow0[leftX - 1] | (gridRow1[leftX - 1] << 3) | (gridRow2[leftX - 1] << 6) | (n << 9) | (c << 12) | (ne << 18) | (e << 21);
							}
							const uint8_t state0 = lookup[index];

							// process middle lanes
							ne = wasm_u8x16_extract_lane(aboveCellsVec, 2);
							e = wasm_u8x16_extract_lane(botTwoVec, 2);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state1 = lookup[index];

							ne = wasm_u8x16_extract_lane(aboveCellsVec, 3);
							e = wasm_u8x16_extract_lane(botTwoVec, 3);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state2 = lookup[index];

							ne = wasm_u8x16_extract_lane(aboveCellsVec, 4);
							e = wasm_u8x16_extract_lane(botTwoVec, 4);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state3 = lookup[index];

							ne = wasm_u8x16_extract_lane(aboveCellsVec, 5);
							e = wasm_u8x16_extract_lane(botTwoVec, 5);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state4 = lookup[index];

							ne = wasm_u8x16_extract_lane(aboveCellsVec, 6);
							e = wasm_u8x16_extract_lane(botTwoVec, 6);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state5 = lookup[index];

							ne = wasm_u8x16_extract_lane(aboveCellsVec, 7);
							e = wasm_u8x16_extract_lane(botTwoVec, 7);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state6 = lookup[index];

							ne = wasm_u8x16_extract_lane(aboveCellsVec, 8);
							e = wasm_u8x16_extract_lane(botTwoVec, 8);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state7 = lookup[index];

							ne = wasm_u8x16_extract_lane(aboveCellsVec, 9);
							e = wasm_u8x16_extract_lane(botTwoVec, 9);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state8 = lookup[index];

							ne = wasm_u8x16_extract_lane(aboveCellsVec, 10);
							e = wasm_u8x16_extract_lane(botTwoVec, 10);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state9 = lookup[index];

							ne = wasm_u8x16_extract_lane(aboveCellsVec, 11);
							e = wasm_u8x16_extract_lane(botTwoVec, 11);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state10 = lookup[index];

							ne = wasm_u8x16_extract_lane(aboveCellsVec, 12);
							e = wasm_u8x16_extract_lane(botTwoVec, 12);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state11 = lookup[index];

							ne = wasm_u8x16_extract_lane(aboveCellsVec, 13);
							e = wasm_u8x16_extract_lane(botTwoVec, 13);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state12 = lookup[index];

							ne = wasm_u8x16_extract_lane(aboveCellsVec, 14);
							e = wasm_u8x16_extract_lane(botTwoVec, 14);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state13 = lookup[index];

							ne = wasm_u8x16_extract_lane(aboveCellsVec, 15);
							e = wasm_u8x16_extract_lane(botTwoVec, 15);
							index = (index >> 9) | (ne << 18) | (e << 21);
							const uint8_t state14 = lookup[index];

							// handle right edge
							uint8_t se;
							if (leftX + 15 == width - 1) {
								ne = 0;
								e = 0;
								se = 0;
							} else {
								ne = *(gridRow0 + leftX + 16);
								e = *(gridRow1 + leftX + 16);
								se = *(gridRow2 + leftX + 16);
							}
							index = (index >> 9) | (ne << 18) | (e << 21) | (se << 24);
							const uint8_t state15 = lookup[index];

							// write the new cells
							v128_t writeVec = wasm_u8x16_make(state0, state1, state2, state3, state4, state5, state6, state7,
								state8, state9, state10, state11, state12, state13, state14, state15);
							wasm_v128_store(nextRow + leftX, writeVec);

							// load new row
							v128_t newCellsVec = wasm_v128_load(nextRow + leftX);

							// get original alive cells
							v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
							uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

							// get new alive cells
							v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
							uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// get new alive cells in correct order
							newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
							newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update population
							population += __builtin_popcount(newAlive);

							// check if any cell was alive in the source
							anyAlive |= origAlive;

							if (newAlive) {
								colOccupied |= newAlive;
								rowOccupied |= rowIndex;
							}

							// next row
							y++;
							rowIndex >>= 1;

							// move the three source rows up
							aboveCellsVec = origCellsVec;
							origCellsVec = belowCellsVec;
							gridRow0 = gridRow1;
							gridRow1 += colourGridWidth;

							// handle bottom of grid
							gridRow2 = (y < height - 1) ? gridRow1 + colourGridWidth : blankColourRow;
							belowCellsVec = (y < height - 1) ? wasm_v128_load(gridRow2 + leftX) : zeroVec;

							botTwoVec = wasm_v128_or(origCellsVec, wasm_i8x16_shl(belowCellsVec, 3));

							// next destination row
							nextRow += colourGridWidth;
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}

EMSCRIPTEN_KEEPALIVE
// compute RuleLoader lookup (3 bit states) next generation for Moore neighbourhood (row and cell level skip)
void nextGenerationRuleLoaderMooreLookup3(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint16_t *const skipDirty,
	uint32_t *const skipState
) {
	// busy fallback: when most rows of the occupied tiles had to be computed in the last measured generation, the skip
	// bookkeeping costs more than it saves, so the plain kernel runs for skipState[6] generations; the skip state is then
	// rebuilt from scratch (skipState[0] no longer matches the counter) and the generation after the rebuild is measured again
	// skipState[6]: plain generations left, skipState[7]: current fallback length (doubles while the pattern stays busy)
	// an invalidation (skipState[0] = 0xffffffff) or a grid size change cancels a fallback in progress
	if (skipState[6] && skipState[0] != 0xffffffff && skipState[4] == width && skipState[5] == height) {
		skipState[6]--;
		nextGenerationRuleLoaderMooreLookup3Plain(colourGrid, nextColourGrid, colourGridWidth, tileGrid16, nextTileGrid16, colourTileHistoryGrid,
			tileGridWidth, tileGridSize, diedGrid, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, lookup,
			width, height, ySize, tileRows, tileCols, blankTileRow, blankTileRowWidth, blankColourRow, counter, bottomRightSet, bottomSet,
			topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, shared);
		return;
	}
	skipState[6] = 0;


	// if the next state of a cell whose neighbourhood is entirely state 0 is 0, then any 16 cell row segment with no
	// non-zero cells in or around it can be skipped
	const uint32_t skipEmpty = (lookup[0] == 0);

	// change-driven tile skip
	// a cell's next state depends only on its Moore neighbourhood, so a tile whose cells and edge neighbours did not
	// change in the previous generation cannot change in this one; its cells are then already correct in the destination
	// buffer (which holds the previous generation) so nothing is written, and its bookkeeping is replayed from a cache
	// cell granularity: only the cells whose Moore neighbourhood changed are computed
	// skipDirty: 2 * tileRows * tileCols uint16, two dirty maps used alternately by counter parity; each entry is a
	// 16 bit mask of the tile's rows that may change (bit r = row r)
	// skipState: SKIP_HEADER words, then 3 words per tile (only the start is used: the last combined totals, see below), then
	// SKIP_GROUP_WORDS words per 16 tile group, then 8 words per tile (16 uint16 row alive masks), then 2 x 8 words per
	// tile (two maps by counter parity: per row a 16 bit mask of the cells that may change, bit i = column i; a dirty
	// row with an empty mask means the whole row), then 4 words per tile of tile contributions (see below)
	// header: [0] expected counter, [1] [2] [3] rule and kernel identity, [4] width, [5] height, [6] [7] busy fallback
	// to invalidate after any external change to the grid (edit, paste, reset, undo, wrap) set skipState[0] = 0xffffffff;
	// to mark cells instead, set the rows' bits in the map the next generation reads (skipDirty + (counter & 1) * tiles)
	// and clear or fill the rows' cell masks (0 or 0xffff = whole row)
	const uint32_t numTiles = tileRows * tileCols;
	// row granularity: each tile's dirty entry is a 16 bit mask of the rows that may change (bit r = row r of the tile)
	uint16_t *const dirtyCur = skipDirty + (counter & 1) * numTiles;
	uint16_t *const dirtyNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	// the 3 words per tile after the header hold the last combined totals, reused while no tile's occupancy changes:
	// [0] generations without an occupancy change (SKIP_STABLE = saved totals valid), [1] population, [2..5] bounding box,
	// then the tile grid they were made from, the next tile grid, and the column and row occupancy
	uint16_t *const lastTiles = (uint16_t *)(tileCache + 6), *const lastNext = lastTiles + tileGridSize;
	uint16_t *const lastCol = lastNext + tileGridSize, *const lastRow = lastCol + columnOccupiedWidth;
	uint32_t *const groupCache = tileCache + 3 * numTiles;
	// per tile, per row: the row's alive bits (in colOccupied order) when it was last computed
	uint16_t *const rowCache = (uint16_t *)(groupCache + tileGridSize * SKIP_GROUP_WORDS);
	// per tile, per row: a 16 bit mask of the cells (bit i = column i) that may change, in two maps used alternately;
	// a dirty row with an empty mask means the whole row (set from outside the iterator)
	uint16_t *const colMask = rowCache + numTiles * 16;
	uint16_t *const cmCur = colMask + (counter & 1) * numTiles * 16;
	uint16_t *const cmNext = colMask + ((counter & 1) ^ 1) * numTiles * 16;
	// per tile, what the tile contributed when it was last computed (an empty tile contributes nothing): population,
	// column and row occupancy, and its bits in the group's next tile set, the groups below and above, and spill flags
	// (4 words per tile after the cell masks: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words in all)
	uint32_t *const tPop = (uint32_t *)(colMask + 2 * numTiles * 16);
	uint16_t *const tCol = (uint16_t *)(tPop + numTiles), *const tRow = tCol + numTiles, *const tNext = tRow + numTiles;
	uint16_t *const tBelow = tNext + numTiles, *const tAbove = tBelow + numTiles;
	uint8_t *const tSpill = (uint8_t *)(tAbove + numTiles);

	// per row of tiles, which groups have a marked tile (bit tw = group tw), in two maps used alternately (after the tile
	// contributions: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words from the start, 4 words per tile row)
	uint64_t *const groupMarks = (uint64_t *)(tileCache + 31 * numTiles + SKIP_GROUP_WORDS * tileGridSize);
	uint64_t *const gmCur = groupMarks + (counter & 1) * tileRows;
	uint64_t *const gmNext = groupMarks + ((counter & 1) ^ 1) * tileRows;

	uint32_t fresh = 0, work8 = 0, occRows = 0;
	if (skipState[0] != counter || skipState[1] != (uint32_t)lookup || skipState[2] != 23u || skipState[3] != 0u || skipState[4] != width || skipState[5] != height) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		fresh = 1;
		memset(dirtyCur, 0xff, numTiles * sizeof(*dirtyCur));
		memset(gmCur, 0xff, tileRows * sizeof(*gmCur));
		memset(gmNext, 0, tileRows * sizeof(*gmNext));
		// tiles outside the tile set are empty, so a zeroed tile cache is right for every tile not computed in this
		// generation (a stale entry would be replayed if such a tile later joined the tile set without changing)
		memset(tileCache, 0, 3 * numTiles * sizeof(*tileCache));
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		memset(rowCache, 0, numTiles * 16 * sizeof(*rowCache));
		memset(dirtyNext, 0, numTiles * sizeof(*dirtyNext));
		memset(colMask, 0, 2 * numTiles * 16 * sizeof(*colMask));
		memset(tPop, 0, 4 * numTiles * sizeof(*tPop));
		skipState[1] = (uint32_t)lookup;
		skipState[2] = 23u;
		skipState[3] = 0u;
		skipState[4] = width;
		skipState[5] = height;
	}
	// (the current maps are cleared as they are consumed, so the next maps start empty)

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0, anyDied = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// the totals can be reused if the tile grid is the one they were made from and no tile's occupancy changes below
	// (once settled the tile grids cannot have changed so there is no need to check)
	const uint32_t settled = tileCache[0] == SKIP_SETTLED;
	const uint32_t sameTiles = settled || (tileCache[0] >= SKIP_STABLE && !memcmp(tileGrid, lastTiles, tileGridSize * sizeof(*tileGrid)));
	uint32_t occupancyChanged = 0;

	// if they cannot be reused then the totals are made in the first pass
	if (!sameTiles) {
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
	}

	// first pass: compute the cells that may change, and update the cached contributions of any tile whose occupancy changed
	uint32_t bottomY = 0;
	for (uint32_t th = 0; th < tileRows; th++) {
		uint16_t *const tileRow = tileGrid + th * tileGridWidth;
		const uint64_t marks = gmCur[th];
		gmCur[th] = 0;
		if (sameTiles) {
			// nothing to do for a row with no marked tile
			if (!marks) {
				bottomY += ySize;
				continue;
			}
		}
		uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *const diedRow = diedGrid + th * tileGridWidth;
		// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
		uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
		uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// (with an unchanged tile grid only the marked groups need looking at)
			if (sameTiles && !((marks >> tw) & 1)) continue;
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const uint16_t *const gd = dirtyCur + groupTile;
			const v128_t gdLo = wasm_v128_load(gd), gdHi = wasm_v128_load(gd + 8);
			const uint32_t gdirty = wasm_v128_any_true(wasm_v128_or(gdLo, gdHi));
			// (with an unchanged tile grid every group's cache is up to date unless one of its tiles is marked)
			if (!gdirty && sameTiles) continue;

			const uint32_t tiles = tileRow[tw];
			if (!(tiles | gdirty)) {
				// empty group
				diedRow[tw] = 0;
				continue;
			}

			// group cache: [0] valid, [1] tiles word, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
			const uint32_t cached = gc[0] && gc[1] == tiles;
			if (gdirty || (tiles && !cached)) {
				const uint32_t laneDirty = wasm_i16x8_bitmask(wasm_i16x8_ne(gdLo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(gdHi, zeroVec)) << 8);
				const uint32_t dirtyBits = __builtin_bitreverse32(laneDirty) >> 16;
				uint32_t diedTiles = 0, groupChanged = 0;
				occRows += 16 * __builtin_popcount(tiles);

				// compute each tile of the set that may change (tile bit b is lane 15 - b)
				for (uint32_t work = tiles & dirtyBits; work; work &= work - 1) {
					const int32_t bit = __builtin_ctz(work);
					const uint32_t tx = (tw << 4) + (15 - bit), leftX = tx * xSize;
					const uint32_t ti = groupTile + (15 - bit);
					const uint32_t dmask = dirtyCur[ti];
					uint16_t *const rc = rowCache + 16 * ti;
					uint16_t *const cmTile = cmCur + 16 * ti;
					uint32_t anyAlive = 0, tileChanged = 0;
	
					// compute only the dirty rows
					for (uint32_t dm2 = dmask; dm2; dm2 &= dm2 - 1) {
						const uint32_t r = __builtin_ctz(dm2);
						const uint32_t y = bottomY + r;
						const uint8_t *const r1 = grid + y * colourGridWidth + leftX;
						const uint8_t *const r0 = (y > 0) ? r1 - colourGridWidth : blankColourRow + leftX;
						// (the row below the last row of the grid is the blank row)
						const uint8_t *const r2 = (y < height - 1) ? r1 + colourGridWidth : blankColourRow + leftX;
						uint8_t *const nr = nextGrid + y * colourGridWidth + leftX;
						uint32_t cm = cmTile[r], rowChg = 0, wholeRow = 1;

						if (cm && __builtin_popcount(cm) <= 6) {
							// only the cells whose neighbourhood changed; the others already hold their value
							uint32_t flips = 0;
							work8 += 10;
							do {
								const uint32_t i = __builtin_ctz(cm);
								cm &= cm - 1;
								const uint32_t hasWest = leftX + i, hasEast = leftX + i + 1 < width;
								const int32_t iw = (int32_t)i - 1;
								const uint32_t nw = hasWest ? r0[iw] : 0, n = r0[i], ne = hasEast ? r0[i + 1] : 0;
								const uint32_t w = hasWest ? r1[iw] : 0, c = r1[i], e = hasEast ? r1[i + 1] : 0;
								const uint32_t sw = hasWest ? r2[iw] : 0, s = r2[i], se = hasEast ? r2[i + 1] : 0;
								const uint32_t v = lookup[(nw | (w << 3) | (sw << 6)) | ((n | (c << 3) | (s << 6)) << 9) | ((ne | (e << 3) | (se << 6)) << 18)];
								nr[i] = (uint8_t)v;
								rowChg |= (uint32_t)(v != c) << i;
								flips |= (uint32_t)(!v != !c);
							} while (cm);
							// the row's occupancy, births and deaths only need work if a cell went to or from state 0
							wholeRow = flips;
						} else {
							const v128_t origCellsVec = wasm_v128_load(r1);
							work8 += 17;
							const uint32_t hasEast = leftX + 16 < width;
							const uint32_t westAbove = leftX ? r0[-1] : 0, westCell = leftX ? r1[-1] : 0, westBelow = leftX ? r2[-1] : 0;
							const uint32_t eastAbove = hasEast ? r0[16] : 0, eastCell = hasEast ? r1[16] : 0, eastBelow = hasEast ? r2[16] : 0;
							if (skipEmpty && !((westCell | eastCell | westAbove | eastAbove | westBelow | eastBelow) || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(wasm_v128_load(r0), origCellsVec), wasm_v128_load(r2))))) {
								// every cell's neighbourhood is all zero so every next state is zero
								wasm_v128_store(nr, zeroVec);
							} else {
								// pack each column (above | centre << 3 | below << 6) and slide a three column index
								// along the row, as the plain kernel does
								uint32_t col[18];
								col[0] = westAbove | (westCell << 3) | (westBelow << 6);
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) col[i + 1] = r0[i] | (r1[i] << 3) | (r2[i] << 6);
								col[17] = eastAbove | (eastCell << 3) | (eastBelow << 6);
								uint32_t index = col[0] | (col[1] << 9);
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) {
									index |= col[i + 2] << 18;
									nr[i] = lookup[index];
									index >>= 9;
								}
							}
							rowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), origCellsVec));
						}

						// note any change in this row of the tile
						if (rowChg) {
							// Moore: a changed cell affects the 3 x 3 block around it, so the changed columns widened by one
							// are marked in this row and the rows above and below, spilling into the neighbouring tiles
							const uint16_t spread = (uint16_t)(rowChg | (rowChg << 1) | (rowChg >> 1));
							const uint32_t west = (rowChg & 1) && tx > 0, east = (rowChg & 0x8000) && tx < tileCols - 1;
							if (r > 0 && r < 15) {
								// the three rows are in this tile
								const uint16_t rows = (uint16_t)(7u << (r - 1));
								uint16_t *const cn = cmNext + 16 * ti + r;
								dirtyNext[ti] |= rows; gmNext[th] |= 1ull << tw;
								cn[-1] |= spread; cn[0] |= spread; cn[1] |= spread;
								if (west) { dirtyNext[ti - 1] |= rows; gmNext[th] |= 1ull << ((tx - 1) >> 4); cn[-17] |= 0x8000; cn[-16] |= 0x8000; cn[-15] |= 0x8000; }
								if (east) { dirtyNext[ti + 1] |= rows; gmNext[th] |= 1ull << ((tx + 1) >> 4); cn[15] |= 1; cn[16] |= 1; cn[17] |= 1; }
							} else {
								for (int32_t dr = -1; dr <= 1; dr++) {
									int32_t rr = (int32_t)r + dr;
									uint32_t t2 = ti, th2 = th;
									if (rr < 0) { if (th == 0) continue; rr = 15; t2 = ti - tileCols; th2 = th - 1; }
									else if (rr > 15) { if (th == tileRows - 1) continue; rr = 0; t2 = ti + tileCols; th2 = th + 1; }
									dirtyNext[t2] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << tw; cmNext[16 * t2 + rr] |= spread;
									if (west) { dirtyNext[t2 - 1] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << ((tx - 1) >> 4); cmNext[16 * (t2 - 1) + rr] |= 0x8000; }
									if (east) { dirtyNext[t2 + 1] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << ((tx + 1) >> 4); cmNext[16 * (t2 + 1) + rr] |= 1; }
								}
							}
						}

						if (wholeRow) {
							// get original and new alive cells
							const uint32_t origAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(r1), zeroVec));
							const uint32_t newAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), zeroVec));
							// cached in column occupied order
							const uint32_t newOcc = __builtin_bitreverse32(newAlive) >> 16;

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// does the tile's occupancy change?
							tileChanged |= (origAlive ^ newAlive) | (newOcc ^ rc[r]);
							rc[r] = (uint16_t)newOcc;

							// check if any cell was alive in the source (rows without a change of occupancy cannot decide this)
							anyAlive |= origAlive;
						}
					}

					// consumed: clear this tile's marks in the current maps
					dirtyCur[ti] = 0;
					wasm_v128_store(cmTile, zeroVec);
					wasm_v128_store(cmTile + 8, zeroVec);

					if (tileChanged) {
						uint32_t nextTiles = 0, belowNextTiles = 0, aboveNextTiles = 0, gSpill = 0;
						uint32_t colOccupied = 0, rowOccupied = 0, neighbours = 0, tilePop = 0;
						groupChanged = 1;
						// the tile's bookkeeping from its 16 cached rows
						{
							const v128_t lo = wasm_v128_load(rc), hi = wasm_v128_load(rc + 8);
							const v128_t pc = wasm_i8x16_add(wasm_i8x16_popcnt(lo), wasm_i8x16_popcnt(hi));
							const v128_t p32 = wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(pc));
							tilePop = wasm_u32x4_extract_lane(p32, 0) + wasm_u32x4_extract_lane(p32, 1) + wasm_u32x4_extract_lane(p32, 2) + wasm_u32x4_extract_lane(p32, 3);
							const v128_t o = wasm_v128_or(lo, hi);
							uint64_t o64 = wasm_u64x2_extract_lane(o, 0) | wasm_u64x2_extract_lane(o, 1);
							o64 |= o64 >> 32; o64 |= o64 >> 16;
							colOccupied = (uint32_t)o64 & 0xffff;
							const uint32_t occ = wasm_i16x8_bitmask(wasm_i16x8_ne(lo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(hi, zeroVec)) << 8);
							rowOccupied = __builtin_bitreverse32(occ) >> 16;
						}

						tPop[ti] = tilePop;
						// the tile's column and row occupied cells
						tCol[ti] = (uint16_t)colOccupied;
						tRow[ti] = (uint16_t)rowOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// the tile's contribution to the group's next tile sets
						tNext[ti] = (uint16_t)nextTiles;
						tBelow[ti] = (uint16_t)belowNextTiles;
						tAbove[ti] = (uint16_t)aboveNextTiles;
						tSpill[ti] = (uint8_t)gSpill;
					}
				}

				// drop marks on tiles of the group outside the tile set (they are not computed)
				for (uint32_t out = dirtyBits & ~tiles; out; out &= out - 1) {
					const uint32_t t2 = groupTile + (15 - __builtin_ctz(out));
					dirtyCur[t2] = 0; wasm_v128_store(cmCur + 16 * t2, zeroVec); wasm_v128_store(cmCur + 16 * t2 + 8, zeroVec);
				}

				if (groupChanged || (tiles && !cached)) {
					occupancyChanged = 1;
					// combine the contributions of the tiles in the set (lane k is tile bit 15 - k)
					const v128_t tilesVec = wasm_i16x8_splat((int16_t)tiles);
					const v128_t laneLo = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(32768, 16384, 8192, 4096, 2048, 1024, 512, 256)), zeroVec);
					const v128_t laneHi = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(128, 64, 32, 16, 8, 4, 2, 1)), zeroVec);
					#define LV_OR16(arr) ({ const v128_t o_ = wasm_v128_or(wasm_v128_and(wasm_v128_load((arr) + groupTile), laneLo), wasm_v128_and(wasm_v128_load((arr) + groupTile + 8), laneHi)); \
						const v128_t o2_ = wasm_v128_or(o_, wasm_i32x4_shuffle(o_, o_, 2, 3, 0, 1)); const v128_t o3_ = wasm_v128_or(o2_, wasm_i32x4_shuffle(o2_, o2_, 1, 0, 3, 2)); \
						(uint32_t)(wasm_u16x8_extract_lane(o3_, 0) | wasm_u16x8_extract_lane(o3_, 1)); })
					const uint32_t nextTiles = LV_OR16(tNext), belowNextTiles = LV_OR16(tBelow), aboveNextTiles = LV_OR16(tAbove), gRow = LV_OR16(tRow);
					#undef LV_OR16
					const v128_t gColLo = wasm_v128_and(wasm_v128_load(tCol + groupTile), laneLo), gColHi = wasm_v128_and(wasm_v128_load(tCol + groupTile + 8), laneHi);
					uint32_t gPop, gSpill;
					{
						const v128_t m0 = wasm_i32x4_extend_low_i16x8(laneLo), m1 = wasm_i32x4_extend_high_i16x8(laneLo), m2 = wasm_i32x4_extend_low_i16x8(laneHi), m3 = wasm_i32x4_extend_high_i16x8(laneHi);
						v128_t p = wasm_i32x4_add(wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile), m0), wasm_v128_and(wasm_v128_load(tPop + groupTile + 4), m1)),
							wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile + 8), m2), wasm_v128_and(wasm_v128_load(tPop + groupTile + 12), m3)));
						p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 2, 3, 0, 1)); p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 1, 0, 3, 2));
						gPop = wasm_u32x4_extract_lane(p, 0);
						v128_t sp = wasm_v128_and(wasm_v128_load(tSpill + groupTile), wasm_i8x16_narrow_i16x8(laneLo, laneHi));
						sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 2, 3, 0, 1)); sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 1, 0, 3, 2));
						const uint32_t s4 = wasm_u32x4_extract_lane(sp, 0);
						gSpill = (s4 | (s4 >> 8) | (s4 >> 16) | (s4 >> 24)) & 0xff;
					}

					gc[0] = 1; gc[1] = tiles; gc[2] = gPop; gc[3] = gRow; gc[4] = nextTiles; gc[5] = belowNextTiles;
					gc[6] = aboveNextTiles; gc[7] = gSpill; gc[8] = diedTiles;
					wasm_v128_store(gc + 9, gColLo); wasm_v128_store(gc + 13, gColHi);
				}
			}

			// add the group to the totals
			if (!sameTiles) {
				if (tiles) anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
				else diedRow[tw] = 0;
			}
		}

		// next tile rows
		bottomY += ySize;
	}

	if (!sameTiles) {
		// the totals were made in the first pass
	} else if (!occupancyChanged) {
		// every tile contributes what it did last time: so do the totals (and no tile died)
		if (!settled) {
			memcpy(nextTileGrid, lastNext, tileGridSize * sizeof(*nextTileGrid));
			memset(diedGrid, 0, tileGridSize * sizeof(*diedGrid));
		}
		memcpy(columnOccupied16, lastCol, columnOccupiedWidth * sizeof(*columnOccupied16));
		memcpy(rowOccupied16, lastRow, rowOccupiedWidth * sizeof(*rowOccupied16));
		population = tileCache[1];
	} else {
		// second pass: combine the cached contributions of every group
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *const tileRow = tileGrid + th * tileGridWidth;
			uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
			uint16_t *const diedRow = diedGrid + th * tileGridWidth;
			// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
			uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
			uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
				if (!tileRow[tw]) { diedRow[tw] = 0; continue; }
				anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
			}
		}
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died (if any did)
	if (anyDied) {
		clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);
	}

	// set the history tile grid to the colour tile grid (once settled it already includes both)
	if (!settled || occupancyChanged) {
		uint32_t y = 0;
		for (; y + 8 <= tileGridSize; y += 8) {
			wasm_v128_store(colourTileHistoryGrid + y, wasm_v128_or(wasm_v128_load(colourTileHistoryGrid + y), wasm_v128_or(wasm_v128_load(tileGrid + y), wasm_v128_load(nextTileGrid + y))));
		}
		for (; y < tileGridSize; y++) colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// decide whether to fall back to the plain kernel (never on a rebuild generation, where every row is computed):
	// work8 is the measured cost of the rows computed, in eighths of a plain kernel row (10 for a row with a few cells to
	// compute, 17 for a whole row), so fall back when it is more than the plain kernel's cost, which is every occupied row
	if (!fresh) {
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			// only the groups that were not skipped have been counted so far: count them all
			occRows = 0;
			for (uint32_t i = 0; i < tileGridSize; i++) occRows += 16 * __builtin_popcount(tileGrid[i]);
		}
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			skipState[7] = skipState[7] ? (skipState[7] < SKIP_BUSY_MAX ? skipState[7] * 2 : SKIP_BUSY_MAX) : SKIP_BUSY_START;
			skipState[6] = skipState[7];
		} else {
			skipState[7] = 0;
		}
	}

	// return data to JS
	skipState[0] = counter + 1;

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	if (sameTiles && !occupancyChanged) {
		for (uint32_t i = 0; i < 4; i++) shared[i] = tileCache[2 + i];
		if (tileCache[0] < SKIP_SETTLED) tileCache[0]++;
	} else {
		(void) updateBoundingBoxSIMD(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
		// save the totals once occupancy has been stable for a few generations: while it keeps changing they would not be
		// reused, and saving them would cost more than it gains
		tileCache[0] = occupancyChanged ? 0 : (tileCache[0] < SKIP_STABLE ? tileCache[0] + 1 : SKIP_STABLE);
		if (tileCache[0] == SKIP_STABLE) {
			tileCache[1] = population;
			for (uint32_t i = 0; i < 4; i++) tileCache[2 + i] = shared[i];
			memcpy(lastTiles, tileGrid, tileGridSize * sizeof(*lastTiles));
			memcpy(lastNext, nextTileGrid, tileGridSize * sizeof(*lastNext));
			memcpy(lastCol, columnOccupied16, columnOccupiedWidth * sizeof(*lastCol));
			memcpy(lastRow, rowOccupied16, rowOccupiedWidth * sizeof(*lastRow));
		}
	}
}


EMSCRIPTEN_KEEPALIVE
// compute RuleLoader rule next generation for Moore neighbourhood using 4 bit lookup
void nextGenerationRuleTreeMoorePartial4(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint32_t *const a,
	uint8_t *const b,
	uint32_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint8_t *const skipDirty,
	uint32_t *const skipState
) {
	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// next state of a cell whose Moore neighbourhood is entirely state 0
	// if this is 0 then any 16 cell row segment with no non-zero cells in or around it can be skipped
	const uint32_t zeroState = b[a[a[lookup[0]]]];
	const uint32_t skipEmpty = (zeroState == 0);

	// change-driven tile skip
	// a cell's next state depends only on its Moore neighbourhood, so a tile that was processed (or skipped) in the
	// previous generation, and in which neither its own cells nor any neighbouring cell inside its neighbourhood changed,
	// cannot change in this generation; the destination buffer then already holds its cells (they are the same as the source)
	// so nothing is written and its bookkeeping is replayed from a cache
	// skipDirty: 2 * tileRows * tileCols bytes, two maps used alternately by counter parity; each byte has SKIP_PROCESSED set
	// if the tile was processed or skipped in the generation that wrote the map and SKIP_DIRTY set if it or a neighbour changed
	// skipState: SKIP_HEADER words, then SKIP_TILE_WORDS per tile, then SKIP_GROUP_WORDS per 16 tile group
	// header: [0] expected counter, [1] [2] [3] rule identity, [4] width, [5] height, [6] kernel, [7] rule identity
	// any change to the grid made outside the iterator must set skipState[0] = 0xffffffff (or mark the affected tiles dirty)
	const uint32_t numTiles = tileRows * tileCols;
	const uint8_t *const skipCur = skipDirty + (counter & 1) * numTiles;
	uint8_t *const skipNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	uint32_t *const groupCache = tileCache + SKIP_TILE_WORDS * numTiles;

	if (skipState[0] != counter || skipState[1] != (uint32_t)a || skipState[2] != (uint32_t)b || skipState[3] != (uint32_t)lookup
		|| skipState[4] != width || skipState[5] != height || skipState[6] != 2 || skipState[7] != 0) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		memset((uint8_t *)skipCur, SKIP_DIRTY, numTiles);
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		skipState[1] = (uint32_t)a;
		skipState[2] = (uint32_t)b;
		skipState[3] = (uint32_t)lookup;
		skipState[4] = width;
		skipState[5] = height;
		skipState[6] = 2;
		skipState[7] = 0;
	}
	memset(skipNext, 0, numTiles);

	// lane i of a 16 tile group is tile bit 15 - i
	const v128_t laneByteVec = wasm_u8x16_make(1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0);
	const v128_t laneBitVec = wasm_u8x16_make(128, 64, 32, 16, 8, 4, 2, 1, 128, 64, 32, 16, 8, 4, 2, 1);
	const v128_t processedVec = wasm_u8x16_splat(SKIP_PROCESSED);


	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// the group's tiles that were processed or skipped last generation with no change in or around them
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const v128_t tileLaneVec = wasm_v128_any_true(wasm_v128_and(wasm_i8x16_swizzle(wasm_i16x8_splat(tiles), laneByteVec), laneBitVec)) ?
				wasm_i8x16_ne(wasm_v128_and(wasm_i8x16_swizzle(wasm_i16x8_splat(tiles), laneByteVec), laneBitVec), zeroVec) : zeroVec;
			const uint32_t groupClean = wasm_i8x16_all_true(wasm_v128_or(wasm_i8x16_eq(wasm_v128_load(skipCur + groupTile), processedVec), wasm_v128_not(tileLaneVec)));

			// group cache: [0] valid, [1] tiles, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const groupEntry = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;

			// check if any are occupied
			if (tiles && groupClean && groupEntry[0] && groupEntry[1] == tiles) {
				// no tile in the group can change: replay the group's cached effects
				population += groupEntry[2];
				rowOccupied16[th] |= groupEntry[3];
				for (uint32_t k = 0; k < 8; k++) {
					columnOccupied16[(tw << 4) + 2 * k] |= groupEntry[9 + k] & 0xffff;
					columnOccupied16[(tw << 4) + 2 * k + 1] |= groupEntry[9 + k] >> 16;
				}
				nextTileRow[tw] |= groupEntry[4];
				if (th > 0) {
					belowNextTileRow[tw] |= groupEntry[5];
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= groupEntry[6];
				}
				const uint32_t spill = groupEntry[7];
				if (spill) {
					if (spill & 1) nextTileRow[tw - 1] |= 1;
					if (spill & 2) nextTileRow[tw + 1] |= (1 << 15);
					if (spill & 4) belowNextTileRow[tw - 1] |= 1;
					if (spill & 8) belowNextTileRow[tw + 1] |= (1 << 15);
					if (spill & 16) aboveNextTileRow[tw - 1] |= 1;
					if (spill & 32) aboveNextTileRow[tw + 1] |= (1 << 15);
				}
				diedTiles = groupEntry[8];

				// the group's tiles were skipped this generation
				wasm_v128_store(skipNext + groupTile, wasm_v128_or(wasm_v128_load(skipNext + groupTile), wasm_v128_and(tileLaneVec, processedVec)));

				// next tile columns
				leftX += xSize << 4;
			} else if (tiles) {
				// the group's effects are collected locally, applied at the end and cached
				uint32_t nextTiles = 0;
				uint32_t belowNextTiles = 0;
				uint32_t aboveNextTiles = 0;
				uint32_t groupRow = 0;
				uint32_t groupSpill = 0;
				uint16_t groupCol[16] = {0};
				const uint32_t groupPopBefore = population;

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// tile cache: [0] population, [1] colOccupied | rowOccupied << 16, [2] anyAlive
						const uint32_t skipX = (tw << 4) + (15 - bit);
						const uint32_t skipTile = th * tileCols + skipX;
						uint32_t *const tileEntry = tileCache + SKIP_TILE_WORDS * skipTile;

						if (skipCur[skipTile] == SKIP_PROCESSED) {
							// neither this tile nor its neighbours changed last generation so the tile cannot change, and the
							// destination already holds its cells: replay the cached bookkeeping (there are no births or deaths)
							population += tileEntry[0];
							colOccupied = tileEntry[1] & 0xffff;
							rowOccupied = tileEntry[1] >> 16;
							anyAlive = tileEntry[2];
							skipNext[skipTile] |= SKIP_PROCESSED;
						} else {
							// lanes in which any cell of this tile changed
							v128_t changedVec = zeroVec;
							const uint32_t popBefore = population;

							// process the bottom row of the tile
							uint32_t rowIndex = 32768;

							// whether the cell to the right of the tile is inside the grid
							const uint32_t hasEast = (leftX + 16 < width);

							const uint32_t hasWest = (leftX > 0);

							// process each row of the tile
							const uint8_t *gridRow1 = grid + bottomY * colourGridWidth + leftX;
							uint8_t *nextRow = nextGrid + bottomY * colourGridWidth + leftX;

							// blank row aligned with this tile so the corner cells can be read at the grid edges
							const uint8_t *blankRow = blankColourRow + leftX;

							for (uint32_t y = bottomY; y < topY; y++) {
								// get the rows above and below handling the grid edges
								const uint8_t *gridRow0 = (y > 0) ? gridRow1 - colourGridWidth : blankRow;
								const uint8_t *gridRow2 = (y < height - 1) ? gridRow1 + colourGridWidth : blankRow;

								// get the 16 cells in this row and the rows above and below
								const v128_t origCellsVec = wasm_v128_load(gridRow1);
								const v128_t aboveCellsVec = wasm_v128_load(gridRow0);
								const v128_t belowCellsVec = wasm_v128_load(gridRow2);

								// get the cells either side of the three rows
								const uint32_t westCell = hasWest ? gridRow1[-1] : 0;
								const uint32_t eastCell = hasEast ? gridRow1[16] : 0;
								const uint32_t aboveWestCell = hasWest ? gridRow0[-1] : 0;
								const uint32_t aboveEastCell = hasEast ? gridRow0[16] : 0;
								const uint32_t belowWestCell = hasWest ? gridRow2[-1] : 0;
								const uint32_t belowEastCell = hasEast ? gridRow2[16] : 0;
								const uint32_t edgeCells = westCell | eastCell | aboveWestCell | aboveEastCell | belowWestCell | belowEastCell;

								if (skipEmpty && !(edgeCells || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(aboveCellsVec, origCellsVec), belowCellsVec)))) {
									// every cell's neighbourhood is all zero so every next state is zero
									// there are no births, deaths or population and no occupancy to record
									wasm_v128_store(nextRow, zeroVec);
								} else {
									v128_t newCellsVec;

									// compute the next state for each of the 16 cells
									// the loop is fully unrolled with no branches so the 16 independent tree walks can overlap
									uint32_t nw = aboveWestCell, n = gridRow0[0];
									uint32_t w = westCell, c = gridRow1[0];
									uint32_t sw = belowWestCell, s = gridRow2[0];

									#pragma clang loop unroll(full)
									for (uint32_t i = 0; i < 16; i++) {
										const uint32_t ne = (i < 15) ? gridRow0[i + 1] : aboveEastCell;
										const uint32_t e = (i < 15) ? gridRow1[i + 1] : eastCell;
										const uint32_t se = (i < 15) ? gridRow2[i + 1] : belowEastCell;
										nextRow[i] = b[a[a[lookup[w | (n << 4) | (se << 8) | (sw << 12) | (ne << 16) | (nw << 20)] + e] + s] + c];

										// shift neighbourhood left
										nw = n;
										n = ne;
										w = c;
										c = e;
										sw = s;
										s = se;
									}

									// load new row
									newCellsVec = wasm_v128_load(nextRow);

									// note which cells in this row changed
									changedVec = wasm_v128_or(changedVec, wasm_i8x16_ne(newCellsVec, origCellsVec));

									// get original alive cells
									v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
									uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

									// get new alive cells
									v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
									uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

									// update births and deaths
									births += __builtin_popcount(newAlive & ~origAlive);
									deaths += __builtin_popcount(origAlive & ~newAlive);

									// get new alive cells in correct order
									newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
									newAlive = wasm_i8x16_bitmask(newAliveVec);

									// update population
									population += __builtin_popcount(newAlive);

									// check if any cell was alive in the source
									anyAlive |= origAlive;

									if (newAlive) {
										colOccupied |= newAlive;
										rowOccupied |= rowIndex;
									}
								}

								// next row
								rowIndex >>= 1;
								gridRow1 += colourGridWidth;
								nextRow += colourGridWidth;
							}

							// save the bookkeeping for when the tile is skipped
							tileEntry[0] = population - popBefore;
							tileEntry[1] = colOccupied | (rowOccupied << 16);
							tileEntry[2] = anyAlive;

							const uint32_t changed = wasm_i8x16_bitmask(changedVec);
							if (changed) {
								// which cells in the first and last rows changed
								const uint32_t tileOffset = bottomY * colourGridWidth + leftX;
								const uint32_t lastOffset = tileOffset + (ySize - 1) * colourGridWidth;
								const uint32_t firstRowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nextGrid + tileOffset), wasm_v128_load(grid + tileOffset)));
								const uint32_t lastRowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nextGrid + lastOffset), wasm_v128_load(grid + lastOffset)));

								// mark this tile, and each neighbouring tile whose neighbourhood includes a changed cell, to be processed
								// next generation
								skipNext[skipTile] |= SKIP_PROCESSED | SKIP_DIRTY;
								const uint32_t hasLeft = (skipX > 0), hasRight = (skipX < tileCols - 1);
								const uint32_t hasBelow = (th > 0), hasAbove = (th < tileRows - 1);
								if ((changed & 1) && hasLeft) skipNext[skipTile - 1] |= SKIP_DIRTY;
								if ((changed & 0x8000) && hasRight) skipNext[skipTile + 1] |= SKIP_DIRTY;
								if (firstRowChg && hasBelow) skipNext[skipTile - tileCols] |= SKIP_DIRTY;
								if (lastRowChg && hasAbove) skipNext[skipTile + tileCols] |= SKIP_DIRTY;
								// Moore: the corner cells also affect the diagonal tiles
								if ((firstRowChg & 1) && hasBelow && hasLeft) skipNext[skipTile - tileCols - 1] |= SKIP_DIRTY;
								if ((firstRowChg & 0x8000) && hasBelow && hasRight) skipNext[skipTile - tileCols + 1] |= SKIP_DIRTY;
								if ((lastRowChg & 1) && hasAbove && hasLeft) skipNext[skipTile + tileCols - 1] |= SKIP_DIRTY;
								if ((lastRowChg & 0x8000) && hasAbove && hasRight) skipNext[skipTile + tileCols + 1] |= SKIP_DIRTY;
							} else {
								skipNext[skipTile] |= SKIP_PROCESSED;
							}
						}

						// update the column and row occupied cells
						groupCol[15 - bit] = colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						groupRow |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}

				// apply the occupancy and the tiles set in the neighbouring groups
				rowOccupied16[th] |= groupRow;
				for (uint32_t k = 0; k < 16; k++) {
					columnOccupied16[(tw << 4) + k] |= groupCol[k];
				}
				if (groupSpill) {
					if (groupSpill & 1) nextTileRow[tw - 1] |= 1;
					if (groupSpill & 2) nextTileRow[tw + 1] |= (1 << 15);
					if (groupSpill & 4) belowNextTileRow[tw - 1] |= 1;
					if (groupSpill & 8) belowNextTileRow[tw + 1] |= (1 << 15);
					if (groupSpill & 16) aboveNextTileRow[tw - 1] |= 1;
					if (groupSpill & 32) aboveNextTileRow[tw + 1] |= (1 << 15);
				}

				// cache the group's effects for when every tile in it is skipped
				groupEntry[0] = 1;
				groupEntry[1] = tiles;
				groupEntry[2] = population - groupPopBefore;
				groupEntry[3] = groupRow;
				groupEntry[4] = nextTiles;
				groupEntry[5] = belowNextTiles;
				groupEntry[6] = aboveNextTiles;
				groupEntry[7] = groupSpill;
				groupEntry[8] = diedTiles;
				for (uint32_t k = 0; k < 8; k++) {
					groupEntry[9 + k] = groupCol[2 * k] | ((uint32_t)groupCol[2 * k + 1] << 16);
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// the next call continues from this generation
	skipState[0] = counter + 1;

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}


// plain RuleTreeVN kernel (no skip), used by the row skip kernel for busy generations
static void nextGenerationRuleTreeVNPlain(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint32_t *const a,
	uint8_t *const b,
	const uint32_t base,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared
) {
	uint32_t n, e, s, w, c;

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;
		uint32_t rightX = leftX + xSize;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t y = bottomY;
						uint32_t rowIndex = 32768;

						// process each row of the tile
						uint8_t *gridRow1 = grid + bottomY * colourGridWidth;
						uint8_t *nextRow = nextGrid + bottomY * colourGridWidth;

						while (y < topY) {
							uint8_t *gridRow0 = blankColourRow;
							uint8_t *gridRow2 = blankColourRow;

							// deal with bottom row of the grid
							if (y > 0) {
								gridRow0 = gridRow1 - colourGridWidth;
							}
							// deal with top row of the grid
							if (y < height - 1) {
								gridRow2 = gridRow1 + colourGridWidth;
							}

							// process each column in the row
							uint32_t x = leftX;

							// get original 16 cells
							v128_t origCellsVec = wasm_v128_load(gridRow1 + leftX);

							// get initial neighbours
							if (x == 0) {
								c = 0;
							} else {
								c = *(gridRow1 + x - 1);
							}
							e = *(gridRow1 + x);

							while (x < rightX - 1) {
								// shift neighbourhood left
								w = c;
								c = e;
								n = *(gridRow0 + x);
								e = *(gridRow1 + x + 1);
								s = *(gridRow2 + x);

								// lookup state
								uint8_t state = b[a[a[a[a[base + n] + w] + e] + s] + c];
								*(nextRow + x) = state;

								// next column
								x++;
							}

							// handle right edge
							w = c;
							c = e;
							n = *(gridRow0 + x);
							if (x == width - 1) {
								e = 0;
							} else {
								e = *(gridRow1 + x + 1);
							}
							s = *(gridRow2 + x);

							// get the next state
							uint8_t state = b[a[a[a[a[base + n] + w] + e] + s] + c];
							*(nextRow + x) = state;

							// load new row
							v128_t newCellsVec = wasm_v128_load(nextRow + leftX);

							// get original alive cells
							v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
							uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

							// get new alive cells
							v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
							uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// get new alive cells in correct order
							newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
							newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update population
							population += __builtin_popcount(newAlive);

							// check if any cell was alive in the source
							anyAlive |= origAlive;

							if (newAlive) {
								colOccupied |= newAlive;
								rowOccupied |= rowIndex;
							}

							// next row
							y++;
							rowIndex >>= 1;
							gridRow1 += colourGridWidth;
							nextRow += colourGridWidth;
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
					rightX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
				rightX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}

EMSCRIPTEN_KEEPALIVE
// compute RuleTree rule next generation for von Neumann neighbourhood (row and cell level skip)
void nextGenerationRuleTreeVN(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint32_t *const a,
	uint8_t *const b,
	const uint32_t base,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint16_t *const skipDirty,
	uint32_t *const skipState
) {
	// busy fallback: when most rows of the occupied tiles had to be computed in the last measured generation, the skip
	// bookkeeping costs more than it saves, so the plain kernel runs for skipState[6] generations; the skip state is then
	// rebuilt from scratch (skipState[0] no longer matches the counter) and the generation after the rebuild is measured again
	// skipState[6]: plain generations left, skipState[7]: current fallback length (doubles while the pattern stays busy)
	// an invalidation (skipState[0] = 0xffffffff) or a grid size change cancels a fallback in progress
	if (skipState[6] && skipState[0] != 0xffffffff && skipState[4] == width && skipState[5] == height) {
		skipState[6]--;
		nextGenerationRuleTreeVNPlain(colourGrid, nextColourGrid, colourGridWidth, tileGrid16, nextTileGrid16, colourTileHistoryGrid,
			tileGridWidth, tileGridSize, diedGrid, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, a, b, base,
			width, height, ySize, tileRows, tileCols, blankTileRow, blankTileRowWidth, blankColourRow, counter, bottomRightSet, bottomSet,
			topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, shared);
		return;
	}
	skipState[6] = 0;


	// if the next state of a cell whose neighbourhood is entirely state 0 is 0, then any 16 cell row segment with no
	// non-zero cells in or around it can be skipped
	const uint32_t skipEmpty = (b[a[a[a[a[base]]]]] == 0);

	// change-driven tile skip
	// a cell's next state depends only on its von Neumann neighbourhood, so a tile whose cells and edge neighbours did not
	// change in the previous generation cannot change in this one; its cells are then already correct in the destination
	// buffer (which holds the previous generation) so nothing is written, and its bookkeeping is replayed from a cache
	// cell granularity: only the cells whose von Neumann neighbourhood changed are computed
	// skipDirty: 2 * tileRows * tileCols uint16, two dirty maps used alternately by counter parity; each entry is a
	// 16 bit mask of the tile's rows that may change (bit r = row r)
	// skipState: SKIP_HEADER words, then 3 words per tile (only the start is used: the last combined totals, see below), then
	// SKIP_GROUP_WORDS words per 16 tile group, then 8 words per tile (16 uint16 row alive masks), then 2 x 8 words per
	// tile (two maps by counter parity: per row a 16 bit mask of the cells that may change, bit i = column i; a dirty
	// row with an empty mask means the whole row), then 4 words per tile of tile contributions (see below)
	// header: [0] expected counter, [1] [2] [3] rule and kernel identity, [4] width, [5] height, [6] [7] busy fallback
	// to invalidate after any external change to the grid (edit, paste, reset, undo, wrap) set skipState[0] = 0xffffffff;
	// to mark cells instead, set the rows' bits in the map the next generation reads (skipDirty + (counter & 1) * tiles)
	// and clear or fill the rows' cell masks (0 or 0xffff = whole row)
	const uint32_t numTiles = tileRows * tileCols;
	// row granularity: each tile's dirty entry is a 16 bit mask of the rows that may change (bit r = row r of the tile)
	uint16_t *const dirtyCur = skipDirty + (counter & 1) * numTiles;
	uint16_t *const dirtyNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	// the 3 words per tile after the header hold the last combined totals, reused while no tile's occupancy changes:
	// [0] generations without an occupancy change (SKIP_STABLE = saved totals valid), [1] population, [2..5] bounding box,
	// then the tile grid they were made from, the next tile grid, and the column and row occupancy
	uint16_t *const lastTiles = (uint16_t *)(tileCache + 6), *const lastNext = lastTiles + tileGridSize;
	uint16_t *const lastCol = lastNext + tileGridSize, *const lastRow = lastCol + columnOccupiedWidth;
	uint32_t *const groupCache = tileCache + 3 * numTiles;
	// per tile, per row: the row's alive bits (in colOccupied order) when it was last computed
	uint16_t *const rowCache = (uint16_t *)(groupCache + tileGridSize * SKIP_GROUP_WORDS);
	// per tile, per row: a 16 bit mask of the cells (bit i = column i) that may change, in two maps used alternately;
	// a dirty row with an empty mask means the whole row (set from outside the iterator)
	uint16_t *const colMask = rowCache + numTiles * 16;
	uint16_t *const cmCur = colMask + (counter & 1) * numTiles * 16;
	uint16_t *const cmNext = colMask + ((counter & 1) ^ 1) * numTiles * 16;
	// per tile, what the tile contributed when it was last computed (an empty tile contributes nothing): population,
	// column and row occupancy, and its bits in the group's next tile set, the groups below and above, and spill flags
	// (4 words per tile after the cell masks: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words in all)
	uint32_t *const tPop = (uint32_t *)(colMask + 2 * numTiles * 16);
	uint16_t *const tCol = (uint16_t *)(tPop + numTiles), *const tRow = tCol + numTiles, *const tNext = tRow + numTiles;
	uint16_t *const tBelow = tNext + numTiles, *const tAbove = tBelow + numTiles;
	uint8_t *const tSpill = (uint8_t *)(tAbove + numTiles);

	// per row of tiles, which groups have a marked tile (bit tw = group tw), in two maps used alternately (after the tile
	// contributions: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words from the start, 4 words per tile row)
	uint64_t *const groupMarks = (uint64_t *)(tileCache + 31 * numTiles + SKIP_GROUP_WORDS * tileGridSize);
	uint64_t *const gmCur = groupMarks + (counter & 1) * tileRows;
	uint64_t *const gmNext = groupMarks + ((counter & 1) ^ 1) * tileRows;

	uint32_t fresh = 0, work8 = 0, occRows = 0;
	if (skipState[0] != counter || skipState[1] != (uint32_t)a || skipState[2] != (uint32_t)b || skipState[3] != (base | (1u << 28)) || skipState[4] != width || skipState[5] != height) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		fresh = 1;
		memset(dirtyCur, 0xff, numTiles * sizeof(*dirtyCur));
		memset(gmCur, 0xff, tileRows * sizeof(*gmCur));
		memset(gmNext, 0, tileRows * sizeof(*gmNext));
		// tiles outside the tile set are empty, so a zeroed tile cache is right for every tile not computed in this
		// generation (a stale entry would be replayed if such a tile later joined the tile set without changing)
		memset(tileCache, 0, 3 * numTiles * sizeof(*tileCache));
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		memset(rowCache, 0, numTiles * 16 * sizeof(*rowCache));
		memset(dirtyNext, 0, numTiles * sizeof(*dirtyNext));
		memset(colMask, 0, 2 * numTiles * 16 * sizeof(*colMask));
		memset(tPop, 0, 4 * numTiles * sizeof(*tPop));
		skipState[1] = (uint32_t)a;
		skipState[2] = (uint32_t)b;
		skipState[3] = (base | (1u << 28));
		skipState[4] = width;
		skipState[5] = height;
	}
	// (the current maps are cleared as they are consumed, so the next maps start empty)

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0, anyDied = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// the totals can be reused if the tile grid is the one they were made from and no tile's occupancy changes below
	// (once settled the tile grids cannot have changed so there is no need to check)
	const uint32_t settled = tileCache[0] == SKIP_SETTLED;
	const uint32_t sameTiles = settled || (tileCache[0] >= SKIP_STABLE && !memcmp(tileGrid, lastTiles, tileGridSize * sizeof(*tileGrid)));
	uint32_t occupancyChanged = 0;

	// if they cannot be reused then the totals are made in the first pass
	if (!sameTiles) {
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
	}

	// first pass: compute the cells that may change, and update the cached contributions of any tile whose occupancy changed
	uint32_t bottomY = 0;
	for (uint32_t th = 0; th < tileRows; th++) {
		uint16_t *const tileRow = tileGrid + th * tileGridWidth;
		const uint64_t marks = gmCur[th];
		gmCur[th] = 0;
		if (sameTiles) {
			// nothing to do for a row with no marked tile
			if (!marks) {
				bottomY += ySize;
				continue;
			}
		}
		uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *const diedRow = diedGrid + th * tileGridWidth;
		// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
		uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
		uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// (with an unchanged tile grid only the marked groups need looking at)
			if (sameTiles && !((marks >> tw) & 1)) continue;
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const uint16_t *const gd = dirtyCur + groupTile;
			const v128_t gdLo = wasm_v128_load(gd), gdHi = wasm_v128_load(gd + 8);
			const uint32_t gdirty = wasm_v128_any_true(wasm_v128_or(gdLo, gdHi));
			// (with an unchanged tile grid every group's cache is up to date unless one of its tiles is marked)
			if (!gdirty && sameTiles) continue;

			const uint32_t tiles = tileRow[tw];
			if (!(tiles | gdirty)) {
				// empty group
				diedRow[tw] = 0;
				continue;
			}

			// group cache: [0] valid, [1] tiles word, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
			const uint32_t cached = gc[0] && gc[1] == tiles;
			if (gdirty || (tiles && !cached)) {
				const uint32_t laneDirty = wasm_i16x8_bitmask(wasm_i16x8_ne(gdLo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(gdHi, zeroVec)) << 8);
				const uint32_t dirtyBits = __builtin_bitreverse32(laneDirty) >> 16;
				uint32_t diedTiles = 0, groupChanged = 0;
				occRows += 16 * __builtin_popcount(tiles);

				// compute each tile of the set that may change (tile bit b is lane 15 - b)
				for (uint32_t work = tiles & dirtyBits; work; work &= work - 1) {
					const int32_t bit = __builtin_ctz(work);
					const uint32_t tx = (tw << 4) + (15 - bit), leftX = tx * xSize;
					const uint32_t ti = groupTile + (15 - bit);
					const uint32_t dmask = dirtyCur[ti];
					uint16_t *const rc = rowCache + 16 * ti;
					uint16_t *const cmTile = cmCur + 16 * ti;
					uint32_t anyAlive = 0, tileChanged = 0;
	
					// compute only the dirty rows
					for (uint32_t dm2 = dmask; dm2; dm2 &= dm2 - 1) {
						const uint32_t r = __builtin_ctz(dm2);
						const uint32_t y = bottomY + r;
						const uint8_t *const r1 = grid + y * colourGridWidth + leftX;
						const uint8_t *const r0 = (y > 0) ? r1 - colourGridWidth : blankColourRow + leftX;
						const uint8_t *const r2 = (y < height - 1) ? r1 + colourGridWidth : blankColourRow + leftX;
						uint8_t *const nr = nextGrid + y * colourGridWidth + leftX;
						uint32_t cm = cmTile[r], rowChg = 0, wholeRow = 1;

						if (cm && __builtin_popcount(cm) <= 6) {
							// only the cells whose neighbourhood changed; the others already hold their value
							uint32_t flips = 0;
							work8 += 4;
							do {
								const uint32_t i = __builtin_ctz(cm);
								cm &= cm - 1;
								const uint32_t c = r1[i];
								const uint32_t w = (leftX + i) ? r1[(int32_t)i - 1] : 0, e = (leftX + i + 1 < width) ? r1[i + 1] : 0;
								const uint32_t v = b[a[a[a[a[base + r0[i]] + w] + e] + r2[i]] + c];
								nr[i] = (uint8_t)v;
								rowChg |= (uint32_t)(v != c) << i;
								flips |= (uint32_t)(!v != !c);
							} while (cm);
							// the row's occupancy, births and deaths only need work if a cell went to or from state 0
							wholeRow = flips;
						} else {
							const v128_t origCellsVec = wasm_v128_load(r1);
							work8 += 11;
							const uint32_t westCell = leftX ? r1[-1] : 0, eastCell = (leftX + 16 < width) ? r1[16] : 0;
							if (skipEmpty && !((westCell | eastCell) || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(wasm_v128_load(r0), origCellsVec), wasm_v128_load(r2))))) {
								// every cell's neighbourhood is all zero so every next state is zero
								wasm_v128_store(nr, zeroVec);
							} else {
								// 16 independent cell computations, fully unrolled so they overlap
								uint32_t w = westCell, c = r1[0];
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) {
									const uint32_t n = r0[i], s = r2[i], e = (i < 15) ? r1[i + 1] : eastCell;
									nr[i] = b[a[a[a[a[base + n] + w] + e] + s] + c];
									w = c;
									c = e;
								}
							}
							rowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), origCellsVec));
						}

						// note any change in this row of the tile
						if (rowChg) {
							// von Neumann: a changed cell affects itself, its east and west neighbours (this row) and the
							// cells directly above and below
							uint16_t *const cn = cmNext + 16 * ti;
							uint32_t dn = 1u << r;
							cn[r] |= (uint16_t)(rowChg | (rowChg << 1) | (rowChg >> 1));
							if (r > 0) { dn |= 1u << (r - 1); cn[r - 1] |= (uint16_t)rowChg; }
							else if (th > 0) { dirtyNext[ti - tileCols] |= 0x8000; gmNext[th - 1] |= 1ull << tw; cmNext[16 * (ti - tileCols) + 15] |= (uint16_t)rowChg; }
							if (r < 15) { dn |= 1u << (r + 1); cn[r + 1] |= (uint16_t)rowChg; }
							else if (th < tileRows - 1) { dirtyNext[ti + tileCols] |= 1; gmNext[th + 1] |= 1ull << tw; cmNext[16 * (ti + tileCols)] |= (uint16_t)rowChg; }
							dirtyNext[ti] |= (uint16_t)dn; gmNext[th] |= 1ull << tw;
							if ((rowChg & 1) && tx > 0) { dirtyNext[ti - 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx - 1) >> 4); cmNext[16 * (ti - 1) + r] |= 0x8000; }
							if ((rowChg & 0x8000) && tx < tileCols - 1) { dirtyNext[ti + 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx + 1) >> 4); cmNext[16 * (ti + 1) + r] |= 1; }
						}

						if (wholeRow) {
							// get original and new alive cells
							const uint32_t origAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(r1), zeroVec));
							const uint32_t newAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), zeroVec));
							// cached in column occupied order
							const uint32_t newOcc = __builtin_bitreverse32(newAlive) >> 16;

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// does the tile's occupancy change?
							tileChanged |= (origAlive ^ newAlive) | (newOcc ^ rc[r]);
							rc[r] = (uint16_t)newOcc;

							// check if any cell was alive in the source (rows without a change of occupancy cannot decide this)
							anyAlive |= origAlive;
						}
					}

					// consumed: clear this tile's marks in the current maps
					dirtyCur[ti] = 0;
					wasm_v128_store(cmTile, zeroVec);
					wasm_v128_store(cmTile + 8, zeroVec);

					if (tileChanged) {
						uint32_t nextTiles = 0, belowNextTiles = 0, aboveNextTiles = 0, gSpill = 0;
						uint32_t colOccupied = 0, rowOccupied = 0, neighbours = 0, tilePop = 0;
						groupChanged = 1;
						// the tile's bookkeeping from its 16 cached rows
						{
							const v128_t lo = wasm_v128_load(rc), hi = wasm_v128_load(rc + 8);
							const v128_t pc = wasm_i8x16_add(wasm_i8x16_popcnt(lo), wasm_i8x16_popcnt(hi));
							const v128_t p32 = wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(pc));
							tilePop = wasm_u32x4_extract_lane(p32, 0) + wasm_u32x4_extract_lane(p32, 1) + wasm_u32x4_extract_lane(p32, 2) + wasm_u32x4_extract_lane(p32, 3);
							const v128_t o = wasm_v128_or(lo, hi);
							uint64_t o64 = wasm_u64x2_extract_lane(o, 0) | wasm_u64x2_extract_lane(o, 1);
							o64 |= o64 >> 32; o64 |= o64 >> 16;
							colOccupied = (uint32_t)o64 & 0xffff;
							const uint32_t occ = wasm_i16x8_bitmask(wasm_i16x8_ne(lo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(hi, zeroVec)) << 8);
							rowOccupied = __builtin_bitreverse32(occ) >> 16;
						}

						tPop[ti] = tilePop;
						// the tile's column and row occupied cells
						tCol[ti] = (uint16_t)colOccupied;
						tRow[ti] = (uint16_t)rowOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// the tile's contribution to the group's next tile sets
						tNext[ti] = (uint16_t)nextTiles;
						tBelow[ti] = (uint16_t)belowNextTiles;
						tAbove[ti] = (uint16_t)aboveNextTiles;
						tSpill[ti] = (uint8_t)gSpill;
					}
				}

				// drop marks on tiles of the group outside the tile set (they are not computed)
				for (uint32_t out = dirtyBits & ~tiles; out; out &= out - 1) {
					const uint32_t t2 = groupTile + (15 - __builtin_ctz(out));
					dirtyCur[t2] = 0; wasm_v128_store(cmCur + 16 * t2, zeroVec); wasm_v128_store(cmCur + 16 * t2 + 8, zeroVec);
				}

				if (groupChanged || (tiles && !cached)) {
					occupancyChanged = 1;
					// combine the contributions of the tiles in the set (lane k is tile bit 15 - k)
					const v128_t tilesVec = wasm_i16x8_splat((int16_t)tiles);
					const v128_t laneLo = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(32768, 16384, 8192, 4096, 2048, 1024, 512, 256)), zeroVec);
					const v128_t laneHi = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(128, 64, 32, 16, 8, 4, 2, 1)), zeroVec);
					#define LV_OR16(arr) ({ const v128_t o_ = wasm_v128_or(wasm_v128_and(wasm_v128_load((arr) + groupTile), laneLo), wasm_v128_and(wasm_v128_load((arr) + groupTile + 8), laneHi)); \
						const v128_t o2_ = wasm_v128_or(o_, wasm_i32x4_shuffle(o_, o_, 2, 3, 0, 1)); const v128_t o3_ = wasm_v128_or(o2_, wasm_i32x4_shuffle(o2_, o2_, 1, 0, 3, 2)); \
						(uint32_t)(wasm_u16x8_extract_lane(o3_, 0) | wasm_u16x8_extract_lane(o3_, 1)); })
					const uint32_t nextTiles = LV_OR16(tNext), belowNextTiles = LV_OR16(tBelow), aboveNextTiles = LV_OR16(tAbove), gRow = LV_OR16(tRow);
					#undef LV_OR16
					const v128_t gColLo = wasm_v128_and(wasm_v128_load(tCol + groupTile), laneLo), gColHi = wasm_v128_and(wasm_v128_load(tCol + groupTile + 8), laneHi);
					uint32_t gPop, gSpill;
					{
						const v128_t m0 = wasm_i32x4_extend_low_i16x8(laneLo), m1 = wasm_i32x4_extend_high_i16x8(laneLo), m2 = wasm_i32x4_extend_low_i16x8(laneHi), m3 = wasm_i32x4_extend_high_i16x8(laneHi);
						v128_t p = wasm_i32x4_add(wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile), m0), wasm_v128_and(wasm_v128_load(tPop + groupTile + 4), m1)),
							wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile + 8), m2), wasm_v128_and(wasm_v128_load(tPop + groupTile + 12), m3)));
						p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 2, 3, 0, 1)); p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 1, 0, 3, 2));
						gPop = wasm_u32x4_extract_lane(p, 0);
						v128_t sp = wasm_v128_and(wasm_v128_load(tSpill + groupTile), wasm_i8x16_narrow_i16x8(laneLo, laneHi));
						sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 2, 3, 0, 1)); sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 1, 0, 3, 2));
						const uint32_t s4 = wasm_u32x4_extract_lane(sp, 0);
						gSpill = (s4 | (s4 >> 8) | (s4 >> 16) | (s4 >> 24)) & 0xff;
					}

					gc[0] = 1; gc[1] = tiles; gc[2] = gPop; gc[3] = gRow; gc[4] = nextTiles; gc[5] = belowNextTiles;
					gc[6] = aboveNextTiles; gc[7] = gSpill; gc[8] = diedTiles;
					wasm_v128_store(gc + 9, gColLo); wasm_v128_store(gc + 13, gColHi);
				}
			}

			// add the group to the totals
			if (!sameTiles) {
				if (tiles) anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
				else diedRow[tw] = 0;
			}
		}

		// next tile rows
		bottomY += ySize;
	}

	if (!sameTiles) {
		// the totals were made in the first pass
	} else if (!occupancyChanged) {
		// every tile contributes what it did last time: so do the totals (and no tile died)
		if (!settled) {
			memcpy(nextTileGrid, lastNext, tileGridSize * sizeof(*nextTileGrid));
			memset(diedGrid, 0, tileGridSize * sizeof(*diedGrid));
		}
		memcpy(columnOccupied16, lastCol, columnOccupiedWidth * sizeof(*columnOccupied16));
		memcpy(rowOccupied16, lastRow, rowOccupiedWidth * sizeof(*rowOccupied16));
		population = tileCache[1];
	} else {
		// second pass: combine the cached contributions of every group
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *const tileRow = tileGrid + th * tileGridWidth;
			uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
			uint16_t *const diedRow = diedGrid + th * tileGridWidth;
			// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
			uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
			uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
				if (!tileRow[tw]) { diedRow[tw] = 0; continue; }
				anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
			}
		}
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died (if any did)
	if (anyDied) {
		clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);
	}

	// set the history tile grid to the colour tile grid (once settled it already includes both)
	if (!settled || occupancyChanged) {
		uint32_t y = 0;
		for (; y + 8 <= tileGridSize; y += 8) {
			wasm_v128_store(colourTileHistoryGrid + y, wasm_v128_or(wasm_v128_load(colourTileHistoryGrid + y), wasm_v128_or(wasm_v128_load(tileGrid + y), wasm_v128_load(nextTileGrid + y))));
		}
		for (; y < tileGridSize; y++) colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// decide whether to fall back to the plain kernel (never on a rebuild generation, where every row is computed):
	// work8 is the measured cost of the rows computed, in eighths of a plain kernel row (4 for a row with a few cells to
	// compute, 11 for a whole row), so fall back when it is more than the plain kernel's cost, which is every occupied row
	if (!fresh) {
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			// only the groups that were not skipped have been counted so far: count them all
			occRows = 0;
			for (uint32_t i = 0; i < tileGridSize; i++) occRows += 16 * __builtin_popcount(tileGrid[i]);
		}
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			skipState[7] = skipState[7] ? (skipState[7] < SKIP_BUSY_MAX ? skipState[7] * 2 : SKIP_BUSY_MAX) : SKIP_BUSY_START;
			skipState[6] = skipState[7];
		} else {
			skipState[7] = 0;
		}
	}

	// return data to JS
	skipState[0] = counter + 1;

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	if (sameTiles && !occupancyChanged) {
		for (uint32_t i = 0; i < 4; i++) shared[i] = tileCache[2 + i];
		if (tileCache[0] < SKIP_SETTLED) tileCache[0]++;
	} else {
		(void) updateBoundingBoxSIMD(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
		// save the totals once occupancy has been stable for a few generations: while it keeps changing they would not be
		// reused, and saving them would cost more than it gains
		tileCache[0] = occupancyChanged ? 0 : (tileCache[0] < SKIP_STABLE ? tileCache[0] + 1 : SKIP_STABLE);
		if (tileCache[0] == SKIP_STABLE) {
			tileCache[1] = population;
			for (uint32_t i = 0; i < 4; i++) tileCache[2 + i] = shared[i];
			memcpy(lastTiles, tileGrid, tileGridSize * sizeof(*lastTiles));
			memcpy(lastNext, nextTileGrid, tileGridSize * sizeof(*lastNext));
			memcpy(lastCol, columnOccupied16, columnOccupiedWidth * sizeof(*lastCol));
			memcpy(lastRow, rowOccupied16, rowOccupiedWidth * sizeof(*lastRow));
		}
	}
}


// plain RuleLoaderVNLookup1 kernel (no skip), used by the row skip kernel for busy generations
static void nextGenerationRuleLoaderVNLookup1Plain(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared
) {
	uint32_t e, n, s;

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// switch buffers each generation
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;
		uint32_t rightX = leftX + xSize;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t y = bottomY;
						uint32_t rowIndex = 32768;

						// process each row of the tile
						uint8_t *gridRow1 = grid + bottomY * colourGridWidth;
						uint8_t *nextRow = nextGrid + bottomY * colourGridWidth;

						while (y < topY) {
							uint8_t *gridRow0 = blankColourRow;
							uint8_t *gridRow2 = blankColourRow;

							// deal with bottom row of the grid
							if (y > 0) {
								gridRow0 = gridRow1 - colourGridWidth;
							}
							// deal with top row of the grid
							if (y < height - 1) {
								gridRow2 = gridRow1 + colourGridWidth;
							}

							// process each column in the row
							uint32_t x = leftX;
							uint32_t index;

							// get original 16 cells
							v128_t origCellsVec = wasm_v128_load(gridRow1 + leftX);

							// process each cell along the tile row
							e = gridRow1[x + 1];
							if (x == 0) {
								// handle left edge of grid
								index = (gridRow1[x] << 3) | (e << 2) | (gridRow0[x] << 1) | gridRow2[x];
							} else {
								index = (gridRow1[x - 1] << 4) | (gridRow1[x] << 3) | (e << 2) | (gridRow0[x] << 1) | gridRow2[x];
							}
							uint8_t state = lookup[index];
							*(nextRow + x) = state;

							// next column
							x++;

							// handle middle cells
							while (x < rightX - 1) {
								// shift neighbourhood left
								n = gridRow0[x];
								e = gridRow1[x + 1];
								s = gridRow2[x];
								index = ((index << 1) & 24) | (e << 2) | (n << 1) | s;

								state = lookup[index];
								*(nextRow + x) = state;

								// next column
								x++;
							}

							// handle right edge
							n = gridRow0[x];
							if (x == width - 1) {
								e = 0;
							} else {
								e = *(gridRow1 + x + 1);
							}
							s = gridRow2[x];
							index = ((index << 1) & 24) | (e << 2) | (n << 1) | s;

							state = lookup[index];
							*(nextRow + x) = state;

							// load new row
							v128_t newCellsVec = wasm_v128_load(nextRow + leftX);

							// get original alive cells
							v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
							uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

							// get new alive cells
							v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
							uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// get new alive cells in correct order
							newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
							newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update population
							population += __builtin_popcount(newAlive);

							// check if any cell was alive in the source
							anyAlive |= origAlive;

							if (newAlive) {
								colOccupied |= newAlive;
								rowOccupied |= rowIndex;
							}

							// next row
							y++;
							rowIndex >>= 1;
							gridRow1 += colourGridWidth;
							nextRow += colourGridWidth;
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
					rightX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
				rightX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}

EMSCRIPTEN_KEEPALIVE
// compute RuleLoader lookup (1 bit states) next generation for von Neumann neighbourhood (row and cell level skip)
void nextGenerationRuleLoaderVNLookup1(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint16_t *const skipDirty,
	uint32_t *const skipState
) {
	// busy fallback: when most rows of the occupied tiles had to be computed in the last measured generation, the skip
	// bookkeeping costs more than it saves, so the plain kernel runs for skipState[6] generations; the skip state is then
	// rebuilt from scratch (skipState[0] no longer matches the counter) and the generation after the rebuild is measured again
	// skipState[6]: plain generations left, skipState[7]: current fallback length (doubles while the pattern stays busy)
	// an invalidation (skipState[0] = 0xffffffff) or a grid size change cancels a fallback in progress
	if (skipState[6] && skipState[0] != 0xffffffff && skipState[4] == width && skipState[5] == height) {
		skipState[6]--;
		nextGenerationRuleLoaderVNLookup1Plain(colourGrid, nextColourGrid, colourGridWidth, tileGrid16, nextTileGrid16, colourTileHistoryGrid,
			tileGridWidth, tileGridSize, diedGrid, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, lookup,
			width, height, ySize, tileRows, tileCols, blankTileRow, blankTileRowWidth, blankColourRow, counter, bottomRightSet, bottomSet,
			topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, shared);
		return;
	}
	skipState[6] = 0;


	// if the next state of a cell whose neighbourhood is entirely state 0 is 0, then any 16 cell row segment with no
	// non-zero cells in or around it can be skipped
	const uint32_t skipEmpty = (lookup[0] == 0);

	// change-driven tile skip
	// a cell's next state depends only on its von Neumann neighbourhood, so a tile whose cells and edge neighbours did not
	// change in the previous generation cannot change in this one; its cells are then already correct in the destination
	// buffer (which holds the previous generation) so nothing is written, and its bookkeeping is replayed from a cache
	// cell granularity: only the cells whose von Neumann neighbourhood changed are computed
	// skipDirty: 2 * tileRows * tileCols uint16, two dirty maps used alternately by counter parity; each entry is a
	// 16 bit mask of the tile's rows that may change (bit r = row r)
	// skipState: SKIP_HEADER words, then 3 words per tile (only the start is used: the last combined totals, see below), then
	// SKIP_GROUP_WORDS words per 16 tile group, then 8 words per tile (16 uint16 row alive masks), then 2 x 8 words per
	// tile (two maps by counter parity: per row a 16 bit mask of the cells that may change, bit i = column i; a dirty
	// row with an empty mask means the whole row), then 4 words per tile of tile contributions (see below)
	// header: [0] expected counter, [1] [2] [3] rule and kernel identity, [4] width, [5] height, [6] [7] busy fallback
	// to invalidate after any external change to the grid (edit, paste, reset, undo, wrap) set skipState[0] = 0xffffffff;
	// to mark cells instead, set the rows' bits in the map the next generation reads (skipDirty + (counter & 1) * tiles)
	// and clear or fill the rows' cell masks (0 or 0xffff = whole row)
	const uint32_t numTiles = tileRows * tileCols;
	// row granularity: each tile's dirty entry is a 16 bit mask of the rows that may change (bit r = row r of the tile)
	uint16_t *const dirtyCur = skipDirty + (counter & 1) * numTiles;
	uint16_t *const dirtyNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	// the 3 words per tile after the header hold the last combined totals, reused while no tile's occupancy changes:
	// [0] generations without an occupancy change (SKIP_STABLE = saved totals valid), [1] population, [2..5] bounding box,
	// then the tile grid they were made from, the next tile grid, and the column and row occupancy
	uint16_t *const lastTiles = (uint16_t *)(tileCache + 6), *const lastNext = lastTiles + tileGridSize;
	uint16_t *const lastCol = lastNext + tileGridSize, *const lastRow = lastCol + columnOccupiedWidth;
	uint32_t *const groupCache = tileCache + 3 * numTiles;
	// per tile, per row: the row's alive bits (in colOccupied order) when it was last computed
	uint16_t *const rowCache = (uint16_t *)(groupCache + tileGridSize * SKIP_GROUP_WORDS);
	// per tile, per row: a 16 bit mask of the cells (bit i = column i) that may change, in two maps used alternately;
	// a dirty row with an empty mask means the whole row (set from outside the iterator)
	uint16_t *const colMask = rowCache + numTiles * 16;
	uint16_t *const cmCur = colMask + (counter & 1) * numTiles * 16;
	uint16_t *const cmNext = colMask + ((counter & 1) ^ 1) * numTiles * 16;
	// per tile, what the tile contributed when it was last computed (an empty tile contributes nothing): population,
	// column and row occupancy, and its bits in the group's next tile set, the groups below and above, and spill flags
	// (4 words per tile after the cell masks: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words in all)
	uint32_t *const tPop = (uint32_t *)(colMask + 2 * numTiles * 16);
	uint16_t *const tCol = (uint16_t *)(tPop + numTiles), *const tRow = tCol + numTiles, *const tNext = tRow + numTiles;
	uint16_t *const tBelow = tNext + numTiles, *const tAbove = tBelow + numTiles;
	uint8_t *const tSpill = (uint8_t *)(tAbove + numTiles);

	// per row of tiles, which groups have a marked tile (bit tw = group tw), in two maps used alternately (after the tile
	// contributions: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words from the start, 4 words per tile row)
	uint64_t *const groupMarks = (uint64_t *)(tileCache + 31 * numTiles + SKIP_GROUP_WORDS * tileGridSize);
	uint64_t *const gmCur = groupMarks + (counter & 1) * tileRows;
	uint64_t *const gmNext = groupMarks + ((counter & 1) ^ 1) * tileRows;

	uint32_t fresh = 0, work8 = 0, occRows = 0;
	if (skipState[0] != counter || skipState[1] != (uint32_t)lookup || skipState[2] != 11u || skipState[3] != 0u || skipState[4] != width || skipState[5] != height) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		fresh = 1;
		memset(dirtyCur, 0xff, numTiles * sizeof(*dirtyCur));
		memset(gmCur, 0xff, tileRows * sizeof(*gmCur));
		memset(gmNext, 0, tileRows * sizeof(*gmNext));
		// tiles outside the tile set are empty, so a zeroed tile cache is right for every tile not computed in this
		// generation (a stale entry would be replayed if such a tile later joined the tile set without changing)
		memset(tileCache, 0, 3 * numTiles * sizeof(*tileCache));
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		memset(rowCache, 0, numTiles * 16 * sizeof(*rowCache));
		memset(dirtyNext, 0, numTiles * sizeof(*dirtyNext));
		memset(colMask, 0, 2 * numTiles * 16 * sizeof(*colMask));
		memset(tPop, 0, 4 * numTiles * sizeof(*tPop));
		skipState[1] = (uint32_t)lookup;
		skipState[2] = 11u;
		skipState[3] = 0u;
		skipState[4] = width;
		skipState[5] = height;
	}
	// (the current maps are cleared as they are consumed, so the next maps start empty)

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0, anyDied = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// the totals can be reused if the tile grid is the one they were made from and no tile's occupancy changes below
	// (once settled the tile grids cannot have changed so there is no need to check)
	const uint32_t settled = tileCache[0] == SKIP_SETTLED;
	const uint32_t sameTiles = settled || (tileCache[0] >= SKIP_STABLE && !memcmp(tileGrid, lastTiles, tileGridSize * sizeof(*tileGrid)));
	uint32_t occupancyChanged = 0;

	// if they cannot be reused then the totals are made in the first pass
	if (!sameTiles) {
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
	}

	// first pass: compute the cells that may change, and update the cached contributions of any tile whose occupancy changed
	uint32_t bottomY = 0;
	for (uint32_t th = 0; th < tileRows; th++) {
		uint16_t *const tileRow = tileGrid + th * tileGridWidth;
		const uint64_t marks = gmCur[th];
		gmCur[th] = 0;
		if (sameTiles) {
			// nothing to do for a row with no marked tile
			if (!marks) {
				bottomY += ySize;
				continue;
			}
		}
		uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *const diedRow = diedGrid + th * tileGridWidth;
		// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
		uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
		uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// (with an unchanged tile grid only the marked groups need looking at)
			if (sameTiles && !((marks >> tw) & 1)) continue;
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const uint16_t *const gd = dirtyCur + groupTile;
			const v128_t gdLo = wasm_v128_load(gd), gdHi = wasm_v128_load(gd + 8);
			const uint32_t gdirty = wasm_v128_any_true(wasm_v128_or(gdLo, gdHi));
			// (with an unchanged tile grid every group's cache is up to date unless one of its tiles is marked)
			if (!gdirty && sameTiles) continue;

			const uint32_t tiles = tileRow[tw];
			if (!(tiles | gdirty)) {
				// empty group
				diedRow[tw] = 0;
				continue;
			}

			// group cache: [0] valid, [1] tiles word, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
			const uint32_t cached = gc[0] && gc[1] == tiles;
			if (gdirty || (tiles && !cached)) {
				const uint32_t laneDirty = wasm_i16x8_bitmask(wasm_i16x8_ne(gdLo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(gdHi, zeroVec)) << 8);
				const uint32_t dirtyBits = __builtin_bitreverse32(laneDirty) >> 16;
				uint32_t diedTiles = 0, groupChanged = 0;
				occRows += 16 * __builtin_popcount(tiles);

				// compute each tile of the set that may change (tile bit b is lane 15 - b)
				for (uint32_t work = tiles & dirtyBits; work; work &= work - 1) {
					const int32_t bit = __builtin_ctz(work);
					const uint32_t tx = (tw << 4) + (15 - bit), leftX = tx * xSize;
					const uint32_t ti = groupTile + (15 - bit);
					const uint32_t dmask = dirtyCur[ti];
					uint16_t *const rc = rowCache + 16 * ti;
					uint16_t *const cmTile = cmCur + 16 * ti;
					uint32_t anyAlive = 0, tileChanged = 0;
	
					// compute only the dirty rows
					for (uint32_t dm2 = dmask; dm2; dm2 &= dm2 - 1) {
						const uint32_t r = __builtin_ctz(dm2);
						const uint32_t y = bottomY + r;
						const uint8_t *const r1 = grid + y * colourGridWidth + leftX;
						const uint8_t *const r0 = (y > 0) ? r1 - colourGridWidth : blankColourRow + leftX;
						const uint8_t *const r2 = (y < height - 1) ? r1 + colourGridWidth : blankColourRow + leftX;
						uint8_t *const nr = nextGrid + y * colourGridWidth + leftX;
						uint32_t cm = cmTile[r], rowChg = 0, wholeRow = 1;

						if (cm && __builtin_popcount(cm) <= 6) {
							// only the cells whose neighbourhood changed; the others already hold their value
							uint32_t flips = 0;
							work8 += 4;
							do {
								const uint32_t i = __builtin_ctz(cm);
								cm &= cm - 1;
								const uint32_t n = r0[i], s = r2[i], c = r1[i];
								const uint32_t w = (leftX + i) ? r1[(int32_t)i - 1] : 0, e = (leftX + i + 1 < width) ? r1[i + 1] : 0;
								const uint32_t v = lookup[(w << 4) | (c << 3) | (e << 2) | (n << 1) | s];
								nr[i] = (uint8_t)v;
								rowChg |= (uint32_t)(v != c) << i;
								flips |= (uint32_t)(!v != !c);
							} while (cm);
							// the row's occupancy, births and deaths only need work if a cell went to or from state 0
							wholeRow = flips;
						} else {
							const v128_t origCellsVec = wasm_v128_load(r1);
							work8 += 10;
							const uint32_t westCell = leftX ? r1[-1] : 0, eastCell = (leftX + 16 < width) ? r1[16] : 0;
							if (skipEmpty && !((westCell | eastCell) || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(wasm_v128_load(r0), origCellsVec), wasm_v128_load(r2))))) {
								// every cell's neighbourhood is all zero so every next state is zero
								wasm_v128_store(nr, zeroVec);
							} else {
								// 16 independent cell computations, fully unrolled so they overlap
								uint32_t w = westCell, c = r1[0];
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) {
									const uint32_t n = r0[i], s = r2[i], e = (i < 15) ? r1[i + 1] : eastCell;
									nr[i] = lookup[(w << 4) | (c << 3) | (e << 2) | (n << 1) | s];
									w = c;
									c = e;
								}
							}
							rowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), origCellsVec));
						}

						// note any change in this row of the tile
						if (rowChg) {
							// von Neumann: a changed cell affects itself, its east and west neighbours (this row) and the
							// cells directly above and below
							uint16_t *const cn = cmNext + 16 * ti;
							uint32_t dn = 1u << r;
							cn[r] |= (uint16_t)(rowChg | (rowChg << 1) | (rowChg >> 1));
							if (r > 0) { dn |= 1u << (r - 1); cn[r - 1] |= (uint16_t)rowChg; }
							else if (th > 0) { dirtyNext[ti - tileCols] |= 0x8000; gmNext[th - 1] |= 1ull << tw; cmNext[16 * (ti - tileCols) + 15] |= (uint16_t)rowChg; }
							if (r < 15) { dn |= 1u << (r + 1); cn[r + 1] |= (uint16_t)rowChg; }
							else if (th < tileRows - 1) { dirtyNext[ti + tileCols] |= 1; gmNext[th + 1] |= 1ull << tw; cmNext[16 * (ti + tileCols)] |= (uint16_t)rowChg; }
							dirtyNext[ti] |= (uint16_t)dn; gmNext[th] |= 1ull << tw;
							if ((rowChg & 1) && tx > 0) { dirtyNext[ti - 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx - 1) >> 4); cmNext[16 * (ti - 1) + r] |= 0x8000; }
							if ((rowChg & 0x8000) && tx < tileCols - 1) { dirtyNext[ti + 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx + 1) >> 4); cmNext[16 * (ti + 1) + r] |= 1; }
						}

						if (wholeRow) {
							// get original and new alive cells
							const uint32_t origAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(r1), zeroVec));
							const uint32_t newAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), zeroVec));
							// cached in column occupied order
							const uint32_t newOcc = __builtin_bitreverse32(newAlive) >> 16;

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// does the tile's occupancy change?
							tileChanged |= (origAlive ^ newAlive) | (newOcc ^ rc[r]);
							rc[r] = (uint16_t)newOcc;

							// check if any cell was alive in the source (rows without a change of occupancy cannot decide this)
							anyAlive |= origAlive;
						}
					}

					// consumed: clear this tile's marks in the current maps
					dirtyCur[ti] = 0;
					wasm_v128_store(cmTile, zeroVec);
					wasm_v128_store(cmTile + 8, zeroVec);

					if (tileChanged) {
						uint32_t nextTiles = 0, belowNextTiles = 0, aboveNextTiles = 0, gSpill = 0;
						uint32_t colOccupied = 0, rowOccupied = 0, neighbours = 0, tilePop = 0;
						groupChanged = 1;
						// the tile's bookkeeping from its 16 cached rows
						{
							const v128_t lo = wasm_v128_load(rc), hi = wasm_v128_load(rc + 8);
							const v128_t pc = wasm_i8x16_add(wasm_i8x16_popcnt(lo), wasm_i8x16_popcnt(hi));
							const v128_t p32 = wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(pc));
							tilePop = wasm_u32x4_extract_lane(p32, 0) + wasm_u32x4_extract_lane(p32, 1) + wasm_u32x4_extract_lane(p32, 2) + wasm_u32x4_extract_lane(p32, 3);
							const v128_t o = wasm_v128_or(lo, hi);
							uint64_t o64 = wasm_u64x2_extract_lane(o, 0) | wasm_u64x2_extract_lane(o, 1);
							o64 |= o64 >> 32; o64 |= o64 >> 16;
							colOccupied = (uint32_t)o64 & 0xffff;
							const uint32_t occ = wasm_i16x8_bitmask(wasm_i16x8_ne(lo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(hi, zeroVec)) << 8);
							rowOccupied = __builtin_bitreverse32(occ) >> 16;
						}

						tPop[ti] = tilePop;
						// the tile's column and row occupied cells
						tCol[ti] = (uint16_t)colOccupied;
						tRow[ti] = (uint16_t)rowOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// the tile's contribution to the group's next tile sets
						tNext[ti] = (uint16_t)nextTiles;
						tBelow[ti] = (uint16_t)belowNextTiles;
						tAbove[ti] = (uint16_t)aboveNextTiles;
						tSpill[ti] = (uint8_t)gSpill;
					}
				}

				// drop marks on tiles of the group outside the tile set (they are not computed)
				for (uint32_t out = dirtyBits & ~tiles; out; out &= out - 1) {
					const uint32_t t2 = groupTile + (15 - __builtin_ctz(out));
					dirtyCur[t2] = 0; wasm_v128_store(cmCur + 16 * t2, zeroVec); wasm_v128_store(cmCur + 16 * t2 + 8, zeroVec);
				}

				if (groupChanged || (tiles && !cached)) {
					occupancyChanged = 1;
					// combine the contributions of the tiles in the set (lane k is tile bit 15 - k)
					const v128_t tilesVec = wasm_i16x8_splat((int16_t)tiles);
					const v128_t laneLo = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(32768, 16384, 8192, 4096, 2048, 1024, 512, 256)), zeroVec);
					const v128_t laneHi = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(128, 64, 32, 16, 8, 4, 2, 1)), zeroVec);
					#define LV_OR16(arr) ({ const v128_t o_ = wasm_v128_or(wasm_v128_and(wasm_v128_load((arr) + groupTile), laneLo), wasm_v128_and(wasm_v128_load((arr) + groupTile + 8), laneHi)); \
						const v128_t o2_ = wasm_v128_or(o_, wasm_i32x4_shuffle(o_, o_, 2, 3, 0, 1)); const v128_t o3_ = wasm_v128_or(o2_, wasm_i32x4_shuffle(o2_, o2_, 1, 0, 3, 2)); \
						(uint32_t)(wasm_u16x8_extract_lane(o3_, 0) | wasm_u16x8_extract_lane(o3_, 1)); })
					const uint32_t nextTiles = LV_OR16(tNext), belowNextTiles = LV_OR16(tBelow), aboveNextTiles = LV_OR16(tAbove), gRow = LV_OR16(tRow);
					#undef LV_OR16
					const v128_t gColLo = wasm_v128_and(wasm_v128_load(tCol + groupTile), laneLo), gColHi = wasm_v128_and(wasm_v128_load(tCol + groupTile + 8), laneHi);
					uint32_t gPop, gSpill;
					{
						const v128_t m0 = wasm_i32x4_extend_low_i16x8(laneLo), m1 = wasm_i32x4_extend_high_i16x8(laneLo), m2 = wasm_i32x4_extend_low_i16x8(laneHi), m3 = wasm_i32x4_extend_high_i16x8(laneHi);
						v128_t p = wasm_i32x4_add(wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile), m0), wasm_v128_and(wasm_v128_load(tPop + groupTile + 4), m1)),
							wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile + 8), m2), wasm_v128_and(wasm_v128_load(tPop + groupTile + 12), m3)));
						p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 2, 3, 0, 1)); p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 1, 0, 3, 2));
						gPop = wasm_u32x4_extract_lane(p, 0);
						v128_t sp = wasm_v128_and(wasm_v128_load(tSpill + groupTile), wasm_i8x16_narrow_i16x8(laneLo, laneHi));
						sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 2, 3, 0, 1)); sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 1, 0, 3, 2));
						const uint32_t s4 = wasm_u32x4_extract_lane(sp, 0);
						gSpill = (s4 | (s4 >> 8) | (s4 >> 16) | (s4 >> 24)) & 0xff;
					}

					gc[0] = 1; gc[1] = tiles; gc[2] = gPop; gc[3] = gRow; gc[4] = nextTiles; gc[5] = belowNextTiles;
					gc[6] = aboveNextTiles; gc[7] = gSpill; gc[8] = diedTiles;
					wasm_v128_store(gc + 9, gColLo); wasm_v128_store(gc + 13, gColHi);
				}
			}

			// add the group to the totals
			if (!sameTiles) {
				if (tiles) anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
				else diedRow[tw] = 0;
			}
		}

		// next tile rows
		bottomY += ySize;
	}

	if (!sameTiles) {
		// the totals were made in the first pass
	} else if (!occupancyChanged) {
		// every tile contributes what it did last time: so do the totals (and no tile died)
		if (!settled) {
			memcpy(nextTileGrid, lastNext, tileGridSize * sizeof(*nextTileGrid));
			memset(diedGrid, 0, tileGridSize * sizeof(*diedGrid));
		}
		memcpy(columnOccupied16, lastCol, columnOccupiedWidth * sizeof(*columnOccupied16));
		memcpy(rowOccupied16, lastRow, rowOccupiedWidth * sizeof(*rowOccupied16));
		population = tileCache[1];
	} else {
		// second pass: combine the cached contributions of every group
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *const tileRow = tileGrid + th * tileGridWidth;
			uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
			uint16_t *const diedRow = diedGrid + th * tileGridWidth;
			// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
			uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
			uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
				if (!tileRow[tw]) { diedRow[tw] = 0; continue; }
				anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
			}
		}
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died (if any did)
	if (anyDied) {
		clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);
	}

	// set the history tile grid to the colour tile grid (once settled it already includes both)
	if (!settled || occupancyChanged) {
		uint32_t y = 0;
		for (; y + 8 <= tileGridSize; y += 8) {
			wasm_v128_store(colourTileHistoryGrid + y, wasm_v128_or(wasm_v128_load(colourTileHistoryGrid + y), wasm_v128_or(wasm_v128_load(tileGrid + y), wasm_v128_load(nextTileGrid + y))));
		}
		for (; y < tileGridSize; y++) colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// decide whether to fall back to the plain kernel (never on a rebuild generation, where every row is computed):
	// work8 is the measured cost of the rows computed, in eighths of a plain kernel row (4 for a row with a few cells to
	// compute, 10 for a whole row), so fall back when it is more than the plain kernel's cost, which is every occupied row
	if (!fresh) {
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			// only the groups that were not skipped have been counted so far: count them all
			occRows = 0;
			for (uint32_t i = 0; i < tileGridSize; i++) occRows += 16 * __builtin_popcount(tileGrid[i]);
		}
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			skipState[7] = skipState[7] ? (skipState[7] < SKIP_BUSY_MAX ? skipState[7] * 2 : SKIP_BUSY_MAX) : SKIP_BUSY_START;
			skipState[6] = skipState[7];
		} else {
			skipState[7] = 0;
		}
	}

	// return data to JS
	skipState[0] = counter + 1;

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	if (sameTiles && !occupancyChanged) {
		for (uint32_t i = 0; i < 4; i++) shared[i] = tileCache[2 + i];
		if (tileCache[0] < SKIP_SETTLED) tileCache[0]++;
	} else {
		(void) updateBoundingBoxSIMD(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
		// save the totals once occupancy has been stable for a few generations: while it keeps changing they would not be
		// reused, and saving them would cost more than it gains
		tileCache[0] = occupancyChanged ? 0 : (tileCache[0] < SKIP_STABLE ? tileCache[0] + 1 : SKIP_STABLE);
		if (tileCache[0] == SKIP_STABLE) {
			tileCache[1] = population;
			for (uint32_t i = 0; i < 4; i++) tileCache[2 + i] = shared[i];
			memcpy(lastTiles, tileGrid, tileGridSize * sizeof(*lastTiles));
			memcpy(lastNext, nextTileGrid, tileGridSize * sizeof(*lastNext));
			memcpy(lastCol, columnOccupied16, columnOccupiedWidth * sizeof(*lastCol));
			memcpy(lastRow, rowOccupied16, rowOccupiedWidth * sizeof(*lastRow));
		}
	}
}


// plain RuleLoaderVNLookup2 kernel (no skip), used by the row skip kernel for busy generations
static void nextGenerationRuleLoaderVNLookup2Plain(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared
) {
	uint32_t e, n, s;

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// switch buffers each generation
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;
		uint32_t rightX = leftX + xSize;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t y = bottomY;
						uint32_t rowIndex = 32768;

						// process each row of the tile
						uint8_t *gridRow1 = grid + bottomY * colourGridWidth;
						uint8_t *nextRow = nextGrid + bottomY * colourGridWidth;

						while (y < topY) {
							uint8_t *gridRow0 = blankColourRow;
							uint8_t *gridRow2 = blankColourRow;

							// deal with bottom row of the grid
							if (y > 0) {
								gridRow0 = gridRow1 - colourGridWidth;
							}
							// deal with top row of the grid
							if (y < height - 1) {
								gridRow2 = gridRow1 + colourGridWidth;
							}

							// process each column in the row
							uint32_t x = leftX;
							uint32_t index;

							// get original 16 cells
							v128_t origCellsVec = wasm_v128_load(gridRow1 + leftX);

							// process each cell along the tile row
							e = gridRow1[x + 1];
							if (x == 0) {
								// handle left edge of grid
								index = (gridRow1[x] << 6) | (e << 4) | (gridRow0[x] << 2) | gridRow2[x];
							} else {
								index = (gridRow1[x - 1] << 8) | (gridRow1[x] << 6) | (e << 4) | (gridRow0[x] << 2) | gridRow2[x];
							}
							uint8_t state = lookup[index];
							*(nextRow + x) = state;

							// next column
							x++;

							// handle middle cells
							while (x < rightX - 1) {
								// shift neighbourhood left
								n = gridRow0[x];
								e = gridRow1[x + 1];
								s = gridRow2[x];
								index = ((index << 2) & 960) | (e << 4) | (n << 2) | s;

								state = lookup[index];
								*(nextRow + x) = state;

								// next column
								x++;
							}

							// handle right edge
							n = gridRow0[x];
							if (x == width - 1) {
								e = 0;
							} else {
								e = *(gridRow1 + x + 1);
							}
							s = gridRow2[x];
							index = ((index << 2) & 960) | (e << 4) | (n << 2) | s;

							state = lookup[index];
							*(nextRow + x) = state;

							// load new row
							v128_t newCellsVec = wasm_v128_load(nextRow + leftX);

							// get original alive cells
							v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
							uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

							// get new alive cells
							v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
							uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// get new alive cells in correct order
							newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
							newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update population
							population += __builtin_popcount(newAlive);

							// check if any cell was alive in the source
							anyAlive |= origAlive;

							if (newAlive) {
								colOccupied |= newAlive;
								rowOccupied |= rowIndex;
							}

							// next row
							y++;
							rowIndex >>= 1;
							gridRow1 += colourGridWidth;
							nextRow += colourGridWidth;
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
					rightX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
				rightX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}

EMSCRIPTEN_KEEPALIVE
// compute RuleLoader lookup (2 bit states) next generation for von Neumann neighbourhood (row and cell level skip)
void nextGenerationRuleLoaderVNLookup2(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint16_t *const skipDirty,
	uint32_t *const skipState
) {
	// busy fallback: when most rows of the occupied tiles had to be computed in the last measured generation, the skip
	// bookkeeping costs more than it saves, so the plain kernel runs for skipState[6] generations; the skip state is then
	// rebuilt from scratch (skipState[0] no longer matches the counter) and the generation after the rebuild is measured again
	// skipState[6]: plain generations left, skipState[7]: current fallback length (doubles while the pattern stays busy)
	// an invalidation (skipState[0] = 0xffffffff) or a grid size change cancels a fallback in progress
	if (skipState[6] && skipState[0] != 0xffffffff && skipState[4] == width && skipState[5] == height) {
		skipState[6]--;
		nextGenerationRuleLoaderVNLookup2Plain(colourGrid, nextColourGrid, colourGridWidth, tileGrid16, nextTileGrid16, colourTileHistoryGrid,
			tileGridWidth, tileGridSize, diedGrid, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, lookup,
			width, height, ySize, tileRows, tileCols, blankTileRow, blankTileRowWidth, blankColourRow, counter, bottomRightSet, bottomSet,
			topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, shared);
		return;
	}
	skipState[6] = 0;


	// if the next state of a cell whose neighbourhood is entirely state 0 is 0, then any 16 cell row segment with no
	// non-zero cells in or around it can be skipped
	const uint32_t skipEmpty = (lookup[0] == 0);

	// change-driven tile skip
	// a cell's next state depends only on its von Neumann neighbourhood, so a tile whose cells and edge neighbours did not
	// change in the previous generation cannot change in this one; its cells are then already correct in the destination
	// buffer (which holds the previous generation) so nothing is written, and its bookkeeping is replayed from a cache
	// cell granularity: only the cells whose von Neumann neighbourhood changed are computed
	// skipDirty: 2 * tileRows * tileCols uint16, two dirty maps used alternately by counter parity; each entry is a
	// 16 bit mask of the tile's rows that may change (bit r = row r)
	// skipState: SKIP_HEADER words, then 3 words per tile (only the start is used: the last combined totals, see below), then
	// SKIP_GROUP_WORDS words per 16 tile group, then 8 words per tile (16 uint16 row alive masks), then 2 x 8 words per
	// tile (two maps by counter parity: per row a 16 bit mask of the cells that may change, bit i = column i; a dirty
	// row with an empty mask means the whole row), then 4 words per tile of tile contributions (see below)
	// header: [0] expected counter, [1] [2] [3] rule and kernel identity, [4] width, [5] height, [6] [7] busy fallback
	// to invalidate after any external change to the grid (edit, paste, reset, undo, wrap) set skipState[0] = 0xffffffff;
	// to mark cells instead, set the rows' bits in the map the next generation reads (skipDirty + (counter & 1) * tiles)
	// and clear or fill the rows' cell masks (0 or 0xffff = whole row)
	const uint32_t numTiles = tileRows * tileCols;
	// row granularity: each tile's dirty entry is a 16 bit mask of the rows that may change (bit r = row r of the tile)
	uint16_t *const dirtyCur = skipDirty + (counter & 1) * numTiles;
	uint16_t *const dirtyNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	// the 3 words per tile after the header hold the last combined totals, reused while no tile's occupancy changes:
	// [0] generations without an occupancy change (SKIP_STABLE = saved totals valid), [1] population, [2..5] bounding box,
	// then the tile grid they were made from, the next tile grid, and the column and row occupancy
	uint16_t *const lastTiles = (uint16_t *)(tileCache + 6), *const lastNext = lastTiles + tileGridSize;
	uint16_t *const lastCol = lastNext + tileGridSize, *const lastRow = lastCol + columnOccupiedWidth;
	uint32_t *const groupCache = tileCache + 3 * numTiles;
	// per tile, per row: the row's alive bits (in colOccupied order) when it was last computed
	uint16_t *const rowCache = (uint16_t *)(groupCache + tileGridSize * SKIP_GROUP_WORDS);
	// per tile, per row: a 16 bit mask of the cells (bit i = column i) that may change, in two maps used alternately;
	// a dirty row with an empty mask means the whole row (set from outside the iterator)
	uint16_t *const colMask = rowCache + numTiles * 16;
	uint16_t *const cmCur = colMask + (counter & 1) * numTiles * 16;
	uint16_t *const cmNext = colMask + ((counter & 1) ^ 1) * numTiles * 16;
	// per tile, what the tile contributed when it was last computed (an empty tile contributes nothing): population,
	// column and row occupancy, and its bits in the group's next tile set, the groups below and above, and spill flags
	// (4 words per tile after the cell masks: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words in all)
	uint32_t *const tPop = (uint32_t *)(colMask + 2 * numTiles * 16);
	uint16_t *const tCol = (uint16_t *)(tPop + numTiles), *const tRow = tCol + numTiles, *const tNext = tRow + numTiles;
	uint16_t *const tBelow = tNext + numTiles, *const tAbove = tBelow + numTiles;
	uint8_t *const tSpill = (uint8_t *)(tAbove + numTiles);

	// per row of tiles, which groups have a marked tile (bit tw = group tw), in two maps used alternately (after the tile
	// contributions: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words from the start, 4 words per tile row)
	uint64_t *const groupMarks = (uint64_t *)(tileCache + 31 * numTiles + SKIP_GROUP_WORDS * tileGridSize);
	uint64_t *const gmCur = groupMarks + (counter & 1) * tileRows;
	uint64_t *const gmNext = groupMarks + ((counter & 1) ^ 1) * tileRows;

	uint32_t fresh = 0, work8 = 0, occRows = 0;
	if (skipState[0] != counter || skipState[1] != (uint32_t)lookup || skipState[2] != 12u || skipState[3] != 0u || skipState[4] != width || skipState[5] != height) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		fresh = 1;
		memset(dirtyCur, 0xff, numTiles * sizeof(*dirtyCur));
		memset(gmCur, 0xff, tileRows * sizeof(*gmCur));
		memset(gmNext, 0, tileRows * sizeof(*gmNext));
		// tiles outside the tile set are empty, so a zeroed tile cache is right for every tile not computed in this
		// generation (a stale entry would be replayed if such a tile later joined the tile set without changing)
		memset(tileCache, 0, 3 * numTiles * sizeof(*tileCache));
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		memset(rowCache, 0, numTiles * 16 * sizeof(*rowCache));
		memset(dirtyNext, 0, numTiles * sizeof(*dirtyNext));
		memset(colMask, 0, 2 * numTiles * 16 * sizeof(*colMask));
		memset(tPop, 0, 4 * numTiles * sizeof(*tPop));
		skipState[1] = (uint32_t)lookup;
		skipState[2] = 12u;
		skipState[3] = 0u;
		skipState[4] = width;
		skipState[5] = height;
	}
	// (the current maps are cleared as they are consumed, so the next maps start empty)

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0, anyDied = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// the totals can be reused if the tile grid is the one they were made from and no tile's occupancy changes below
	// (once settled the tile grids cannot have changed so there is no need to check)
	const uint32_t settled = tileCache[0] == SKIP_SETTLED;
	const uint32_t sameTiles = settled || (tileCache[0] >= SKIP_STABLE && !memcmp(tileGrid, lastTiles, tileGridSize * sizeof(*tileGrid)));
	uint32_t occupancyChanged = 0;

	// if they cannot be reused then the totals are made in the first pass
	if (!sameTiles) {
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
	}

	// first pass: compute the cells that may change, and update the cached contributions of any tile whose occupancy changed
	uint32_t bottomY = 0;
	for (uint32_t th = 0; th < tileRows; th++) {
		uint16_t *const tileRow = tileGrid + th * tileGridWidth;
		const uint64_t marks = gmCur[th];
		gmCur[th] = 0;
		if (sameTiles) {
			// nothing to do for a row with no marked tile
			if (!marks) {
				bottomY += ySize;
				continue;
			}
		}
		uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *const diedRow = diedGrid + th * tileGridWidth;
		// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
		uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
		uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// (with an unchanged tile grid only the marked groups need looking at)
			if (sameTiles && !((marks >> tw) & 1)) continue;
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const uint16_t *const gd = dirtyCur + groupTile;
			const v128_t gdLo = wasm_v128_load(gd), gdHi = wasm_v128_load(gd + 8);
			const uint32_t gdirty = wasm_v128_any_true(wasm_v128_or(gdLo, gdHi));
			// (with an unchanged tile grid every group's cache is up to date unless one of its tiles is marked)
			if (!gdirty && sameTiles) continue;

			const uint32_t tiles = tileRow[tw];
			if (!(tiles | gdirty)) {
				// empty group
				diedRow[tw] = 0;
				continue;
			}

			// group cache: [0] valid, [1] tiles word, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
			const uint32_t cached = gc[0] && gc[1] == tiles;
			if (gdirty || (tiles && !cached)) {
				const uint32_t laneDirty = wasm_i16x8_bitmask(wasm_i16x8_ne(gdLo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(gdHi, zeroVec)) << 8);
				const uint32_t dirtyBits = __builtin_bitreverse32(laneDirty) >> 16;
				uint32_t diedTiles = 0, groupChanged = 0;
				occRows += 16 * __builtin_popcount(tiles);

				// compute each tile of the set that may change (tile bit b is lane 15 - b)
				for (uint32_t work = tiles & dirtyBits; work; work &= work - 1) {
					const int32_t bit = __builtin_ctz(work);
					const uint32_t tx = (tw << 4) + (15 - bit), leftX = tx * xSize;
					const uint32_t ti = groupTile + (15 - bit);
					const uint32_t dmask = dirtyCur[ti];
					uint16_t *const rc = rowCache + 16 * ti;
					uint16_t *const cmTile = cmCur + 16 * ti;
					uint32_t anyAlive = 0, tileChanged = 0;
	
					// compute only the dirty rows
					for (uint32_t dm2 = dmask; dm2; dm2 &= dm2 - 1) {
						const uint32_t r = __builtin_ctz(dm2);
						const uint32_t y = bottomY + r;
						const uint8_t *const r1 = grid + y * colourGridWidth + leftX;
						const uint8_t *const r0 = (y > 0) ? r1 - colourGridWidth : blankColourRow + leftX;
						const uint8_t *const r2 = (y < height - 1) ? r1 + colourGridWidth : blankColourRow + leftX;
						uint8_t *const nr = nextGrid + y * colourGridWidth + leftX;
						uint32_t cm = cmTile[r], rowChg = 0, wholeRow = 1;

						if (cm && __builtin_popcount(cm) <= 6) {
							// only the cells whose neighbourhood changed; the others already hold their value
							uint32_t flips = 0;
							work8 += 4;
							do {
								const uint32_t i = __builtin_ctz(cm);
								cm &= cm - 1;
								const uint32_t n = r0[i], s = r2[i], c = r1[i];
								const uint32_t w = (leftX + i) ? r1[(int32_t)i - 1] : 0, e = (leftX + i + 1 < width) ? r1[i + 1] : 0;
								const uint32_t v = lookup[(w << 8) | (c << 6) | (e << 4) | (n << 2) | s];
								nr[i] = (uint8_t)v;
								rowChg |= (uint32_t)(v != c) << i;
								flips |= (uint32_t)(!v != !c);
							} while (cm);
							// the row's occupancy, births and deaths only need work if a cell went to or from state 0
							wholeRow = flips;
						} else {
							const v128_t origCellsVec = wasm_v128_load(r1);
							work8 += 10;
							const uint32_t westCell = leftX ? r1[-1] : 0, eastCell = (leftX + 16 < width) ? r1[16] : 0;
							if (skipEmpty && !((westCell | eastCell) || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(wasm_v128_load(r0), origCellsVec), wasm_v128_load(r2))))) {
								// every cell's neighbourhood is all zero so every next state is zero
								wasm_v128_store(nr, zeroVec);
							} else {
								// 16 independent cell computations, fully unrolled so they overlap
								uint32_t w = westCell, c = r1[0];
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) {
									const uint32_t n = r0[i], s = r2[i], e = (i < 15) ? r1[i + 1] : eastCell;
									nr[i] = lookup[(w << 8) | (c << 6) | (e << 4) | (n << 2) | s];
									w = c;
									c = e;
								}
							}
							rowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), origCellsVec));
						}

						// note any change in this row of the tile
						if (rowChg) {
							// von Neumann: a changed cell affects itself, its east and west neighbours (this row) and the
							// cells directly above and below
							uint16_t *const cn = cmNext + 16 * ti;
							uint32_t dn = 1u << r;
							cn[r] |= (uint16_t)(rowChg | (rowChg << 1) | (rowChg >> 1));
							if (r > 0) { dn |= 1u << (r - 1); cn[r - 1] |= (uint16_t)rowChg; }
							else if (th > 0) { dirtyNext[ti - tileCols] |= 0x8000; gmNext[th - 1] |= 1ull << tw; cmNext[16 * (ti - tileCols) + 15] |= (uint16_t)rowChg; }
							if (r < 15) { dn |= 1u << (r + 1); cn[r + 1] |= (uint16_t)rowChg; }
							else if (th < tileRows - 1) { dirtyNext[ti + tileCols] |= 1; gmNext[th + 1] |= 1ull << tw; cmNext[16 * (ti + tileCols)] |= (uint16_t)rowChg; }
							dirtyNext[ti] |= (uint16_t)dn; gmNext[th] |= 1ull << tw;
							if ((rowChg & 1) && tx > 0) { dirtyNext[ti - 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx - 1) >> 4); cmNext[16 * (ti - 1) + r] |= 0x8000; }
							if ((rowChg & 0x8000) && tx < tileCols - 1) { dirtyNext[ti + 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx + 1) >> 4); cmNext[16 * (ti + 1) + r] |= 1; }
						}

						if (wholeRow) {
							// get original and new alive cells
							const uint32_t origAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(r1), zeroVec));
							const uint32_t newAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), zeroVec));
							// cached in column occupied order
							const uint32_t newOcc = __builtin_bitreverse32(newAlive) >> 16;

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// does the tile's occupancy change?
							tileChanged |= (origAlive ^ newAlive) | (newOcc ^ rc[r]);
							rc[r] = (uint16_t)newOcc;

							// check if any cell was alive in the source (rows without a change of occupancy cannot decide this)
							anyAlive |= origAlive;
						}
					}

					// consumed: clear this tile's marks in the current maps
					dirtyCur[ti] = 0;
					wasm_v128_store(cmTile, zeroVec);
					wasm_v128_store(cmTile + 8, zeroVec);

					if (tileChanged) {
						uint32_t nextTiles = 0, belowNextTiles = 0, aboveNextTiles = 0, gSpill = 0;
						uint32_t colOccupied = 0, rowOccupied = 0, neighbours = 0, tilePop = 0;
						groupChanged = 1;
						// the tile's bookkeeping from its 16 cached rows
						{
							const v128_t lo = wasm_v128_load(rc), hi = wasm_v128_load(rc + 8);
							const v128_t pc = wasm_i8x16_add(wasm_i8x16_popcnt(lo), wasm_i8x16_popcnt(hi));
							const v128_t p32 = wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(pc));
							tilePop = wasm_u32x4_extract_lane(p32, 0) + wasm_u32x4_extract_lane(p32, 1) + wasm_u32x4_extract_lane(p32, 2) + wasm_u32x4_extract_lane(p32, 3);
							const v128_t o = wasm_v128_or(lo, hi);
							uint64_t o64 = wasm_u64x2_extract_lane(o, 0) | wasm_u64x2_extract_lane(o, 1);
							o64 |= o64 >> 32; o64 |= o64 >> 16;
							colOccupied = (uint32_t)o64 & 0xffff;
							const uint32_t occ = wasm_i16x8_bitmask(wasm_i16x8_ne(lo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(hi, zeroVec)) << 8);
							rowOccupied = __builtin_bitreverse32(occ) >> 16;
						}

						tPop[ti] = tilePop;
						// the tile's column and row occupied cells
						tCol[ti] = (uint16_t)colOccupied;
						tRow[ti] = (uint16_t)rowOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// the tile's contribution to the group's next tile sets
						tNext[ti] = (uint16_t)nextTiles;
						tBelow[ti] = (uint16_t)belowNextTiles;
						tAbove[ti] = (uint16_t)aboveNextTiles;
						tSpill[ti] = (uint8_t)gSpill;
					}
				}

				// drop marks on tiles of the group outside the tile set (they are not computed)
				for (uint32_t out = dirtyBits & ~tiles; out; out &= out - 1) {
					const uint32_t t2 = groupTile + (15 - __builtin_ctz(out));
					dirtyCur[t2] = 0; wasm_v128_store(cmCur + 16 * t2, zeroVec); wasm_v128_store(cmCur + 16 * t2 + 8, zeroVec);
				}

				if (groupChanged || (tiles && !cached)) {
					occupancyChanged = 1;
					// combine the contributions of the tiles in the set (lane k is tile bit 15 - k)
					const v128_t tilesVec = wasm_i16x8_splat((int16_t)tiles);
					const v128_t laneLo = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(32768, 16384, 8192, 4096, 2048, 1024, 512, 256)), zeroVec);
					const v128_t laneHi = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(128, 64, 32, 16, 8, 4, 2, 1)), zeroVec);
					#define LV_OR16(arr) ({ const v128_t o_ = wasm_v128_or(wasm_v128_and(wasm_v128_load((arr) + groupTile), laneLo), wasm_v128_and(wasm_v128_load((arr) + groupTile + 8), laneHi)); \
						const v128_t o2_ = wasm_v128_or(o_, wasm_i32x4_shuffle(o_, o_, 2, 3, 0, 1)); const v128_t o3_ = wasm_v128_or(o2_, wasm_i32x4_shuffle(o2_, o2_, 1, 0, 3, 2)); \
						(uint32_t)(wasm_u16x8_extract_lane(o3_, 0) | wasm_u16x8_extract_lane(o3_, 1)); })
					const uint32_t nextTiles = LV_OR16(tNext), belowNextTiles = LV_OR16(tBelow), aboveNextTiles = LV_OR16(tAbove), gRow = LV_OR16(tRow);
					#undef LV_OR16
					const v128_t gColLo = wasm_v128_and(wasm_v128_load(tCol + groupTile), laneLo), gColHi = wasm_v128_and(wasm_v128_load(tCol + groupTile + 8), laneHi);
					uint32_t gPop, gSpill;
					{
						const v128_t m0 = wasm_i32x4_extend_low_i16x8(laneLo), m1 = wasm_i32x4_extend_high_i16x8(laneLo), m2 = wasm_i32x4_extend_low_i16x8(laneHi), m3 = wasm_i32x4_extend_high_i16x8(laneHi);
						v128_t p = wasm_i32x4_add(wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile), m0), wasm_v128_and(wasm_v128_load(tPop + groupTile + 4), m1)),
							wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile + 8), m2), wasm_v128_and(wasm_v128_load(tPop + groupTile + 12), m3)));
						p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 2, 3, 0, 1)); p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 1, 0, 3, 2));
						gPop = wasm_u32x4_extract_lane(p, 0);
						v128_t sp = wasm_v128_and(wasm_v128_load(tSpill + groupTile), wasm_i8x16_narrow_i16x8(laneLo, laneHi));
						sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 2, 3, 0, 1)); sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 1, 0, 3, 2));
						const uint32_t s4 = wasm_u32x4_extract_lane(sp, 0);
						gSpill = (s4 | (s4 >> 8) | (s4 >> 16) | (s4 >> 24)) & 0xff;
					}

					gc[0] = 1; gc[1] = tiles; gc[2] = gPop; gc[3] = gRow; gc[4] = nextTiles; gc[5] = belowNextTiles;
					gc[6] = aboveNextTiles; gc[7] = gSpill; gc[8] = diedTiles;
					wasm_v128_store(gc + 9, gColLo); wasm_v128_store(gc + 13, gColHi);
				}
			}

			// add the group to the totals
			if (!sameTiles) {
				if (tiles) anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
				else diedRow[tw] = 0;
			}
		}

		// next tile rows
		bottomY += ySize;
	}

	if (!sameTiles) {
		// the totals were made in the first pass
	} else if (!occupancyChanged) {
		// every tile contributes what it did last time: so do the totals (and no tile died)
		if (!settled) {
			memcpy(nextTileGrid, lastNext, tileGridSize * sizeof(*nextTileGrid));
			memset(diedGrid, 0, tileGridSize * sizeof(*diedGrid));
		}
		memcpy(columnOccupied16, lastCol, columnOccupiedWidth * sizeof(*columnOccupied16));
		memcpy(rowOccupied16, lastRow, rowOccupiedWidth * sizeof(*rowOccupied16));
		population = tileCache[1];
	} else {
		// second pass: combine the cached contributions of every group
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *const tileRow = tileGrid + th * tileGridWidth;
			uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
			uint16_t *const diedRow = diedGrid + th * tileGridWidth;
			// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
			uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
			uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
				if (!tileRow[tw]) { diedRow[tw] = 0; continue; }
				anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
			}
		}
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died (if any did)
	if (anyDied) {
		clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);
	}

	// set the history tile grid to the colour tile grid (once settled it already includes both)
	if (!settled || occupancyChanged) {
		uint32_t y = 0;
		for (; y + 8 <= tileGridSize; y += 8) {
			wasm_v128_store(colourTileHistoryGrid + y, wasm_v128_or(wasm_v128_load(colourTileHistoryGrid + y), wasm_v128_or(wasm_v128_load(tileGrid + y), wasm_v128_load(nextTileGrid + y))));
		}
		for (; y < tileGridSize; y++) colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// decide whether to fall back to the plain kernel (never on a rebuild generation, where every row is computed):
	// work8 is the measured cost of the rows computed, in eighths of a plain kernel row (4 for a row with a few cells to
	// compute, 10 for a whole row), so fall back when it is more than the plain kernel's cost, which is every occupied row
	if (!fresh) {
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			// only the groups that were not skipped have been counted so far: count them all
			occRows = 0;
			for (uint32_t i = 0; i < tileGridSize; i++) occRows += 16 * __builtin_popcount(tileGrid[i]);
		}
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			skipState[7] = skipState[7] ? (skipState[7] < SKIP_BUSY_MAX ? skipState[7] * 2 : SKIP_BUSY_MAX) : SKIP_BUSY_START;
			skipState[6] = skipState[7];
		} else {
			skipState[7] = 0;
		}
	}

	// return data to JS
	skipState[0] = counter + 1;

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	if (sameTiles && !occupancyChanged) {
		for (uint32_t i = 0; i < 4; i++) shared[i] = tileCache[2 + i];
		if (tileCache[0] < SKIP_SETTLED) tileCache[0]++;
	} else {
		(void) updateBoundingBoxSIMD(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
		// save the totals once occupancy has been stable for a few generations: while it keeps changing they would not be
		// reused, and saving them would cost more than it gains
		tileCache[0] = occupancyChanged ? 0 : (tileCache[0] < SKIP_STABLE ? tileCache[0] + 1 : SKIP_STABLE);
		if (tileCache[0] == SKIP_STABLE) {
			tileCache[1] = population;
			for (uint32_t i = 0; i < 4; i++) tileCache[2 + i] = shared[i];
			memcpy(lastTiles, tileGrid, tileGridSize * sizeof(*lastTiles));
			memcpy(lastNext, nextTileGrid, tileGridSize * sizeof(*lastNext));
			memcpy(lastCol, columnOccupied16, columnOccupiedWidth * sizeof(*lastCol));
			memcpy(lastRow, rowOccupied16, rowOccupiedWidth * sizeof(*lastRow));
		}
	}
}


// plain RuleLoaderVNLookup3 kernel (no skip), used by the row skip kernel for busy generations
static void nextGenerationRuleLoaderVNLookup3Plain(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared
) {
	uint32_t e, n, s;

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// switch buffers each generation
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;
		uint32_t rightX = leftX + xSize;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t y = bottomY;
						uint32_t rowIndex = 32768;

						// process each row of the tile
						uint8_t *gridRow1 = grid + bottomY * colourGridWidth;
						uint8_t *nextRow = nextGrid + bottomY * colourGridWidth;

						while (y < topY) {
							uint8_t *gridRow0 = blankColourRow;
							uint8_t *gridRow2 = blankColourRow;

							// deal with bottom row of the grid
							if (y > 0) {
								gridRow0 = gridRow1 - colourGridWidth;
							}
							// deal with top row of the grid
							if (y < height - 1) {
								gridRow2 = gridRow1 + colourGridWidth;
							}

							// process each column in the row
							uint32_t x = leftX;
							uint32_t index;

							// get original 16 cells
							v128_t origCellsVec = wasm_v128_load(gridRow1 + leftX);

							// process each cell along the tile row
							e = gridRow1[x + 1];
							if (x == 0) {
								// handle left edge of grid
								index = (gridRow1[x] << 9) | (e << 6) | (gridRow0[x] << 3) | gridRow2[x];
							} else {
								index = (gridRow1[x - 1] << 12) | (gridRow1[x] << 9) | (e << 6) | (gridRow0[x] << 3) | gridRow2[x];
							}
							uint8_t state = lookup[index];
							*(nextRow + x) = state;

							// next column
							x++;

							// handle middle cells
							while (x < rightX - 1) {
								// shift neighbourhood left
								n = gridRow0[x];
								e = gridRow1[x + 1];
								s = gridRow2[x];
								index = ((index << 3) & 32256) | (e << 6) | (n << 3) | s;

								state = lookup[index];
								*(nextRow + x) = state;

								// next column
								x++;
							}

							// handle right edge
							n = gridRow0[x];
							if (x == width - 1) {
								e = 0;
							} else {
								e = *(gridRow1 + x + 1);
							}
							s = gridRow2[x];
							index = ((index << 3) & 32256) | (e << 6) | (n << 3) | s;

							state = lookup[index];
							*(nextRow + x) = state;

							// load new row
							v128_t newCellsVec = wasm_v128_load(nextRow + leftX);

							// get original alive cells
							v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
							uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

							// get new alive cells
							v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
							uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// get new alive cells in correct order
							newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
							newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update population
							population += __builtin_popcount(newAlive);

							// check if any cell was alive in the source
							anyAlive |= origAlive;

							if (newAlive) {
								colOccupied |= newAlive;
								rowOccupied |= rowIndex;
							}

							// next row
							y++;
							rowIndex >>= 1;
							gridRow1 += colourGridWidth;
							nextRow += colourGridWidth;
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
					rightX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
				rightX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}

EMSCRIPTEN_KEEPALIVE
// compute RuleLoader lookup (3 bit states) next generation for von Neumann neighbourhood (row and cell level skip)
void nextGenerationRuleLoaderVNLookup3(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint16_t *const skipDirty,
	uint32_t *const skipState
) {
	// busy fallback: when most rows of the occupied tiles had to be computed in the last measured generation, the skip
	// bookkeeping costs more than it saves, so the plain kernel runs for skipState[6] generations; the skip state is then
	// rebuilt from scratch (skipState[0] no longer matches the counter) and the generation after the rebuild is measured again
	// skipState[6]: plain generations left, skipState[7]: current fallback length (doubles while the pattern stays busy)
	// an invalidation (skipState[0] = 0xffffffff) or a grid size change cancels a fallback in progress
	if (skipState[6] && skipState[0] != 0xffffffff && skipState[4] == width && skipState[5] == height) {
		skipState[6]--;
		nextGenerationRuleLoaderVNLookup3Plain(colourGrid, nextColourGrid, colourGridWidth, tileGrid16, nextTileGrid16, colourTileHistoryGrid,
			tileGridWidth, tileGridSize, diedGrid, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, lookup,
			width, height, ySize, tileRows, tileCols, blankTileRow, blankTileRowWidth, blankColourRow, counter, bottomRightSet, bottomSet,
			topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, shared);
		return;
	}
	skipState[6] = 0;


	// if the next state of a cell whose neighbourhood is entirely state 0 is 0, then any 16 cell row segment with no
	// non-zero cells in or around it can be skipped
	const uint32_t skipEmpty = (lookup[0] == 0);

	// change-driven tile skip
	// a cell's next state depends only on its von Neumann neighbourhood, so a tile whose cells and edge neighbours did not
	// change in the previous generation cannot change in this one; its cells are then already correct in the destination
	// buffer (which holds the previous generation) so nothing is written, and its bookkeeping is replayed from a cache
	// cell granularity: only the cells whose von Neumann neighbourhood changed are computed
	// skipDirty: 2 * tileRows * tileCols uint16, two dirty maps used alternately by counter parity; each entry is a
	// 16 bit mask of the tile's rows that may change (bit r = row r)
	// skipState: SKIP_HEADER words, then 3 words per tile (only the start is used: the last combined totals, see below), then
	// SKIP_GROUP_WORDS words per 16 tile group, then 8 words per tile (16 uint16 row alive masks), then 2 x 8 words per
	// tile (two maps by counter parity: per row a 16 bit mask of the cells that may change, bit i = column i; a dirty
	// row with an empty mask means the whole row), then 4 words per tile of tile contributions (see below)
	// header: [0] expected counter, [1] [2] [3] rule and kernel identity, [4] width, [5] height, [6] [7] busy fallback
	// to invalidate after any external change to the grid (edit, paste, reset, undo, wrap) set skipState[0] = 0xffffffff;
	// to mark cells instead, set the rows' bits in the map the next generation reads (skipDirty + (counter & 1) * tiles)
	// and clear or fill the rows' cell masks (0 or 0xffff = whole row)
	const uint32_t numTiles = tileRows * tileCols;
	// row granularity: each tile's dirty entry is a 16 bit mask of the rows that may change (bit r = row r of the tile)
	uint16_t *const dirtyCur = skipDirty + (counter & 1) * numTiles;
	uint16_t *const dirtyNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	// the 3 words per tile after the header hold the last combined totals, reused while no tile's occupancy changes:
	// [0] generations without an occupancy change (SKIP_STABLE = saved totals valid), [1] population, [2..5] bounding box,
	// then the tile grid they were made from, the next tile grid, and the column and row occupancy
	uint16_t *const lastTiles = (uint16_t *)(tileCache + 6), *const lastNext = lastTiles + tileGridSize;
	uint16_t *const lastCol = lastNext + tileGridSize, *const lastRow = lastCol + columnOccupiedWidth;
	uint32_t *const groupCache = tileCache + 3 * numTiles;
	// per tile, per row: the row's alive bits (in colOccupied order) when it was last computed
	uint16_t *const rowCache = (uint16_t *)(groupCache + tileGridSize * SKIP_GROUP_WORDS);
	// per tile, per row: a 16 bit mask of the cells (bit i = column i) that may change, in two maps used alternately;
	// a dirty row with an empty mask means the whole row (set from outside the iterator)
	uint16_t *const colMask = rowCache + numTiles * 16;
	uint16_t *const cmCur = colMask + (counter & 1) * numTiles * 16;
	uint16_t *const cmNext = colMask + ((counter & 1) ^ 1) * numTiles * 16;
	// per tile, what the tile contributed when it was last computed (an empty tile contributes nothing): population,
	// column and row occupancy, and its bits in the group's next tile set, the groups below and above, and spill flags
	// (4 words per tile after the cell masks: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words in all)
	uint32_t *const tPop = (uint32_t *)(colMask + 2 * numTiles * 16);
	uint16_t *const tCol = (uint16_t *)(tPop + numTiles), *const tRow = tCol + numTiles, *const tNext = tRow + numTiles;
	uint16_t *const tBelow = tNext + numTiles, *const tAbove = tBelow + numTiles;
	uint8_t *const tSpill = (uint8_t *)(tAbove + numTiles);

	// per row of tiles, which groups have a marked tile (bit tw = group tw), in two maps used alternately (after the tile
	// contributions: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words from the start, 4 words per tile row)
	uint64_t *const groupMarks = (uint64_t *)(tileCache + 31 * numTiles + SKIP_GROUP_WORDS * tileGridSize);
	uint64_t *const gmCur = groupMarks + (counter & 1) * tileRows;
	uint64_t *const gmNext = groupMarks + ((counter & 1) ^ 1) * tileRows;

	uint32_t fresh = 0, work8 = 0, occRows = 0;
	if (skipState[0] != counter || skipState[1] != (uint32_t)lookup || skipState[2] != 13u || skipState[3] != 0u || skipState[4] != width || skipState[5] != height) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		fresh = 1;
		memset(dirtyCur, 0xff, numTiles * sizeof(*dirtyCur));
		memset(gmCur, 0xff, tileRows * sizeof(*gmCur));
		memset(gmNext, 0, tileRows * sizeof(*gmNext));
		// tiles outside the tile set are empty, so a zeroed tile cache is right for every tile not computed in this
		// generation (a stale entry would be replayed if such a tile later joined the tile set without changing)
		memset(tileCache, 0, 3 * numTiles * sizeof(*tileCache));
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		memset(rowCache, 0, numTiles * 16 * sizeof(*rowCache));
		memset(dirtyNext, 0, numTiles * sizeof(*dirtyNext));
		memset(colMask, 0, 2 * numTiles * 16 * sizeof(*colMask));
		memset(tPop, 0, 4 * numTiles * sizeof(*tPop));
		skipState[1] = (uint32_t)lookup;
		skipState[2] = 13u;
		skipState[3] = 0u;
		skipState[4] = width;
		skipState[5] = height;
	}
	// (the current maps are cleared as they are consumed, so the next maps start empty)

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0, anyDied = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// the totals can be reused if the tile grid is the one they were made from and no tile's occupancy changes below
	// (once settled the tile grids cannot have changed so there is no need to check)
	const uint32_t settled = tileCache[0] == SKIP_SETTLED;
	const uint32_t sameTiles = settled || (tileCache[0] >= SKIP_STABLE && !memcmp(tileGrid, lastTiles, tileGridSize * sizeof(*tileGrid)));
	uint32_t occupancyChanged = 0;

	// if they cannot be reused then the totals are made in the first pass
	if (!sameTiles) {
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
	}

	// first pass: compute the cells that may change, and update the cached contributions of any tile whose occupancy changed
	uint32_t bottomY = 0;
	for (uint32_t th = 0; th < tileRows; th++) {
		uint16_t *const tileRow = tileGrid + th * tileGridWidth;
		const uint64_t marks = gmCur[th];
		gmCur[th] = 0;
		if (sameTiles) {
			// nothing to do for a row with no marked tile
			if (!marks) {
				bottomY += ySize;
				continue;
			}
		}
		uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *const diedRow = diedGrid + th * tileGridWidth;
		// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
		uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
		uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// (with an unchanged tile grid only the marked groups need looking at)
			if (sameTiles && !((marks >> tw) & 1)) continue;
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const uint16_t *const gd = dirtyCur + groupTile;
			const v128_t gdLo = wasm_v128_load(gd), gdHi = wasm_v128_load(gd + 8);
			const uint32_t gdirty = wasm_v128_any_true(wasm_v128_or(gdLo, gdHi));
			// (with an unchanged tile grid every group's cache is up to date unless one of its tiles is marked)
			if (!gdirty && sameTiles) continue;

			const uint32_t tiles = tileRow[tw];
			if (!(tiles | gdirty)) {
				// empty group
				diedRow[tw] = 0;
				continue;
			}

			// group cache: [0] valid, [1] tiles word, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
			const uint32_t cached = gc[0] && gc[1] == tiles;
			if (gdirty || (tiles && !cached)) {
				const uint32_t laneDirty = wasm_i16x8_bitmask(wasm_i16x8_ne(gdLo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(gdHi, zeroVec)) << 8);
				const uint32_t dirtyBits = __builtin_bitreverse32(laneDirty) >> 16;
				uint32_t diedTiles = 0, groupChanged = 0;
				occRows += 16 * __builtin_popcount(tiles);

				// compute each tile of the set that may change (tile bit b is lane 15 - b)
				for (uint32_t work = tiles & dirtyBits; work; work &= work - 1) {
					const int32_t bit = __builtin_ctz(work);
					const uint32_t tx = (tw << 4) + (15 - bit), leftX = tx * xSize;
					const uint32_t ti = groupTile + (15 - bit);
					const uint32_t dmask = dirtyCur[ti];
					uint16_t *const rc = rowCache + 16 * ti;
					uint16_t *const cmTile = cmCur + 16 * ti;
					uint32_t anyAlive = 0, tileChanged = 0;
	
					// compute only the dirty rows
					for (uint32_t dm2 = dmask; dm2; dm2 &= dm2 - 1) {
						const uint32_t r = __builtin_ctz(dm2);
						const uint32_t y = bottomY + r;
						const uint8_t *const r1 = grid + y * colourGridWidth + leftX;
						const uint8_t *const r0 = (y > 0) ? r1 - colourGridWidth : blankColourRow + leftX;
						const uint8_t *const r2 = (y < height - 1) ? r1 + colourGridWidth : blankColourRow + leftX;
						uint8_t *const nr = nextGrid + y * colourGridWidth + leftX;
						uint32_t cm = cmTile[r], rowChg = 0, wholeRow = 1;

						if (cm && __builtin_popcount(cm) <= 6) {
							// only the cells whose neighbourhood changed; the others already hold their value
							uint32_t flips = 0;
							work8 += 4;
							do {
								const uint32_t i = __builtin_ctz(cm);
								cm &= cm - 1;
								const uint32_t n = r0[i], s = r2[i], c = r1[i];
								const uint32_t w = (leftX + i) ? r1[(int32_t)i - 1] : 0, e = (leftX + i + 1 < width) ? r1[i + 1] : 0;
								const uint32_t v = lookup[(w << 12) | (c << 9) | (e << 6) | (n << 3) | s];
								nr[i] = (uint8_t)v;
								rowChg |= (uint32_t)(v != c) << i;
								flips |= (uint32_t)(!v != !c);
							} while (cm);
							// the row's occupancy, births and deaths only need work if a cell went to or from state 0
							wholeRow = flips;
						} else {
							const v128_t origCellsVec = wasm_v128_load(r1);
							work8 += 10;
							const uint32_t westCell = leftX ? r1[-1] : 0, eastCell = (leftX + 16 < width) ? r1[16] : 0;
							if (skipEmpty && !((westCell | eastCell) || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(wasm_v128_load(r0), origCellsVec), wasm_v128_load(r2))))) {
								// every cell's neighbourhood is all zero so every next state is zero
								wasm_v128_store(nr, zeroVec);
							} else {
								// 16 independent cell computations, fully unrolled so they overlap
								uint32_t w = westCell, c = r1[0];
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) {
									const uint32_t n = r0[i], s = r2[i], e = (i < 15) ? r1[i + 1] : eastCell;
									nr[i] = lookup[(w << 12) | (c << 9) | (e << 6) | (n << 3) | s];
									w = c;
									c = e;
								}
							}
							rowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), origCellsVec));
						}

						// note any change in this row of the tile
						if (rowChg) {
							// von Neumann: a changed cell affects itself, its east and west neighbours (this row) and the
							// cells directly above and below
							uint16_t *const cn = cmNext + 16 * ti;
							uint32_t dn = 1u << r;
							cn[r] |= (uint16_t)(rowChg | (rowChg << 1) | (rowChg >> 1));
							if (r > 0) { dn |= 1u << (r - 1); cn[r - 1] |= (uint16_t)rowChg; }
							else if (th > 0) { dirtyNext[ti - tileCols] |= 0x8000; gmNext[th - 1] |= 1ull << tw; cmNext[16 * (ti - tileCols) + 15] |= (uint16_t)rowChg; }
							if (r < 15) { dn |= 1u << (r + 1); cn[r + 1] |= (uint16_t)rowChg; }
							else if (th < tileRows - 1) { dirtyNext[ti + tileCols] |= 1; gmNext[th + 1] |= 1ull << tw; cmNext[16 * (ti + tileCols)] |= (uint16_t)rowChg; }
							dirtyNext[ti] |= (uint16_t)dn; gmNext[th] |= 1ull << tw;
							if ((rowChg & 1) && tx > 0) { dirtyNext[ti - 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx - 1) >> 4); cmNext[16 * (ti - 1) + r] |= 0x8000; }
							if ((rowChg & 0x8000) && tx < tileCols - 1) { dirtyNext[ti + 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx + 1) >> 4); cmNext[16 * (ti + 1) + r] |= 1; }
						}

						if (wholeRow) {
							// get original and new alive cells
							const uint32_t origAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(r1), zeroVec));
							const uint32_t newAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), zeroVec));
							// cached in column occupied order
							const uint32_t newOcc = __builtin_bitreverse32(newAlive) >> 16;

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// does the tile's occupancy change?
							tileChanged |= (origAlive ^ newAlive) | (newOcc ^ rc[r]);
							rc[r] = (uint16_t)newOcc;

							// check if any cell was alive in the source (rows without a change of occupancy cannot decide this)
							anyAlive |= origAlive;
						}
					}

					// consumed: clear this tile's marks in the current maps
					dirtyCur[ti] = 0;
					wasm_v128_store(cmTile, zeroVec);
					wasm_v128_store(cmTile + 8, zeroVec);

					if (tileChanged) {
						uint32_t nextTiles = 0, belowNextTiles = 0, aboveNextTiles = 0, gSpill = 0;
						uint32_t colOccupied = 0, rowOccupied = 0, neighbours = 0, tilePop = 0;
						groupChanged = 1;
						// the tile's bookkeeping from its 16 cached rows
						{
							const v128_t lo = wasm_v128_load(rc), hi = wasm_v128_load(rc + 8);
							const v128_t pc = wasm_i8x16_add(wasm_i8x16_popcnt(lo), wasm_i8x16_popcnt(hi));
							const v128_t p32 = wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(pc));
							tilePop = wasm_u32x4_extract_lane(p32, 0) + wasm_u32x4_extract_lane(p32, 1) + wasm_u32x4_extract_lane(p32, 2) + wasm_u32x4_extract_lane(p32, 3);
							const v128_t o = wasm_v128_or(lo, hi);
							uint64_t o64 = wasm_u64x2_extract_lane(o, 0) | wasm_u64x2_extract_lane(o, 1);
							o64 |= o64 >> 32; o64 |= o64 >> 16;
							colOccupied = (uint32_t)o64 & 0xffff;
							const uint32_t occ = wasm_i16x8_bitmask(wasm_i16x8_ne(lo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(hi, zeroVec)) << 8);
							rowOccupied = __builtin_bitreverse32(occ) >> 16;
						}

						tPop[ti] = tilePop;
						// the tile's column and row occupied cells
						tCol[ti] = (uint16_t)colOccupied;
						tRow[ti] = (uint16_t)rowOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// the tile's contribution to the group's next tile sets
						tNext[ti] = (uint16_t)nextTiles;
						tBelow[ti] = (uint16_t)belowNextTiles;
						tAbove[ti] = (uint16_t)aboveNextTiles;
						tSpill[ti] = (uint8_t)gSpill;
					}
				}

				// drop marks on tiles of the group outside the tile set (they are not computed)
				for (uint32_t out = dirtyBits & ~tiles; out; out &= out - 1) {
					const uint32_t t2 = groupTile + (15 - __builtin_ctz(out));
					dirtyCur[t2] = 0; wasm_v128_store(cmCur + 16 * t2, zeroVec); wasm_v128_store(cmCur + 16 * t2 + 8, zeroVec);
				}

				if (groupChanged || (tiles && !cached)) {
					occupancyChanged = 1;
					// combine the contributions of the tiles in the set (lane k is tile bit 15 - k)
					const v128_t tilesVec = wasm_i16x8_splat((int16_t)tiles);
					const v128_t laneLo = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(32768, 16384, 8192, 4096, 2048, 1024, 512, 256)), zeroVec);
					const v128_t laneHi = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(128, 64, 32, 16, 8, 4, 2, 1)), zeroVec);
					#define LV_OR16(arr) ({ const v128_t o_ = wasm_v128_or(wasm_v128_and(wasm_v128_load((arr) + groupTile), laneLo), wasm_v128_and(wasm_v128_load((arr) + groupTile + 8), laneHi)); \
						const v128_t o2_ = wasm_v128_or(o_, wasm_i32x4_shuffle(o_, o_, 2, 3, 0, 1)); const v128_t o3_ = wasm_v128_or(o2_, wasm_i32x4_shuffle(o2_, o2_, 1, 0, 3, 2)); \
						(uint32_t)(wasm_u16x8_extract_lane(o3_, 0) | wasm_u16x8_extract_lane(o3_, 1)); })
					const uint32_t nextTiles = LV_OR16(tNext), belowNextTiles = LV_OR16(tBelow), aboveNextTiles = LV_OR16(tAbove), gRow = LV_OR16(tRow);
					#undef LV_OR16
					const v128_t gColLo = wasm_v128_and(wasm_v128_load(tCol + groupTile), laneLo), gColHi = wasm_v128_and(wasm_v128_load(tCol + groupTile + 8), laneHi);
					uint32_t gPop, gSpill;
					{
						const v128_t m0 = wasm_i32x4_extend_low_i16x8(laneLo), m1 = wasm_i32x4_extend_high_i16x8(laneLo), m2 = wasm_i32x4_extend_low_i16x8(laneHi), m3 = wasm_i32x4_extend_high_i16x8(laneHi);
						v128_t p = wasm_i32x4_add(wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile), m0), wasm_v128_and(wasm_v128_load(tPop + groupTile + 4), m1)),
							wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile + 8), m2), wasm_v128_and(wasm_v128_load(tPop + groupTile + 12), m3)));
						p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 2, 3, 0, 1)); p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 1, 0, 3, 2));
						gPop = wasm_u32x4_extract_lane(p, 0);
						v128_t sp = wasm_v128_and(wasm_v128_load(tSpill + groupTile), wasm_i8x16_narrow_i16x8(laneLo, laneHi));
						sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 2, 3, 0, 1)); sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 1, 0, 3, 2));
						const uint32_t s4 = wasm_u32x4_extract_lane(sp, 0);
						gSpill = (s4 | (s4 >> 8) | (s4 >> 16) | (s4 >> 24)) & 0xff;
					}

					gc[0] = 1; gc[1] = tiles; gc[2] = gPop; gc[3] = gRow; gc[4] = nextTiles; gc[5] = belowNextTiles;
					gc[6] = aboveNextTiles; gc[7] = gSpill; gc[8] = diedTiles;
					wasm_v128_store(gc + 9, gColLo); wasm_v128_store(gc + 13, gColHi);
				}
			}

			// add the group to the totals
			if (!sameTiles) {
				if (tiles) anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
				else diedRow[tw] = 0;
			}
		}

		// next tile rows
		bottomY += ySize;
	}

	if (!sameTiles) {
		// the totals were made in the first pass
	} else if (!occupancyChanged) {
		// every tile contributes what it did last time: so do the totals (and no tile died)
		if (!settled) {
			memcpy(nextTileGrid, lastNext, tileGridSize * sizeof(*nextTileGrid));
			memset(diedGrid, 0, tileGridSize * sizeof(*diedGrid));
		}
		memcpy(columnOccupied16, lastCol, columnOccupiedWidth * sizeof(*columnOccupied16));
		memcpy(rowOccupied16, lastRow, rowOccupiedWidth * sizeof(*rowOccupied16));
		population = tileCache[1];
	} else {
		// second pass: combine the cached contributions of every group
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *const tileRow = tileGrid + th * tileGridWidth;
			uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
			uint16_t *const diedRow = diedGrid + th * tileGridWidth;
			// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
			uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
			uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
				if (!tileRow[tw]) { diedRow[tw] = 0; continue; }
				anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
			}
		}
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died (if any did)
	if (anyDied) {
		clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);
	}

	// set the history tile grid to the colour tile grid (once settled it already includes both)
	if (!settled || occupancyChanged) {
		uint32_t y = 0;
		for (; y + 8 <= tileGridSize; y += 8) {
			wasm_v128_store(colourTileHistoryGrid + y, wasm_v128_or(wasm_v128_load(colourTileHistoryGrid + y), wasm_v128_or(wasm_v128_load(tileGrid + y), wasm_v128_load(nextTileGrid + y))));
		}
		for (; y < tileGridSize; y++) colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// decide whether to fall back to the plain kernel (never on a rebuild generation, where every row is computed):
	// work8 is the measured cost of the rows computed, in eighths of a plain kernel row (4 for a row with a few cells to
	// compute, 10 for a whole row), so fall back when it is more than the plain kernel's cost, which is every occupied row
	if (!fresh) {
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			// only the groups that were not skipped have been counted so far: count them all
			occRows = 0;
			for (uint32_t i = 0; i < tileGridSize; i++) occRows += 16 * __builtin_popcount(tileGrid[i]);
		}
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			skipState[7] = skipState[7] ? (skipState[7] < SKIP_BUSY_MAX ? skipState[7] * 2 : SKIP_BUSY_MAX) : SKIP_BUSY_START;
			skipState[6] = skipState[7];
		} else {
			skipState[7] = 0;
		}
	}

	// return data to JS
	skipState[0] = counter + 1;

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	if (sameTiles && !occupancyChanged) {
		for (uint32_t i = 0; i < 4; i++) shared[i] = tileCache[2 + i];
		if (tileCache[0] < SKIP_SETTLED) tileCache[0]++;
	} else {
		(void) updateBoundingBoxSIMD(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
		// save the totals once occupancy has been stable for a few generations: while it keeps changing they would not be
		// reused, and saving them would cost more than it gains
		tileCache[0] = occupancyChanged ? 0 : (tileCache[0] < SKIP_STABLE ? tileCache[0] + 1 : SKIP_STABLE);
		if (tileCache[0] == SKIP_STABLE) {
			tileCache[1] = population;
			for (uint32_t i = 0; i < 4; i++) tileCache[2 + i] = shared[i];
			memcpy(lastTiles, tileGrid, tileGridSize * sizeof(*lastTiles));
			memcpy(lastNext, nextTileGrid, tileGridSize * sizeof(*lastNext));
			memcpy(lastCol, columnOccupied16, columnOccupiedWidth * sizeof(*lastCol));
			memcpy(lastRow, rowOccupied16, rowOccupiedWidth * sizeof(*lastRow));
		}
	}
}


// plain RuleLoaderVNLookup4 kernel (no skip), used by the row skip kernel for busy generations
static void nextGenerationRuleLoaderVNLookup4Plain(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared
) {
	uint32_t e, n, s;

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// switch buffers each generation
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;
		uint32_t rightX = leftX + xSize;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t y = bottomY;
						uint32_t rowIndex = 32768;

						// process each row of the tile
						uint8_t *gridRow1 = grid + bottomY * colourGridWidth;
						uint8_t *nextRow = nextGrid + bottomY * colourGridWidth;

						while (y < topY) {
							uint8_t *gridRow0 = blankColourRow;
							uint8_t *gridRow2 = blankColourRow;

							// deal with bottom row of the grid
							if (y > 0) {
								gridRow0 = gridRow1 - colourGridWidth;
							}
							// deal with top row of the grid
							if (y < height - 1) {
								gridRow2 = gridRow1 + colourGridWidth;
							}

							// process each column in the row
							uint32_t x = leftX;
							uint32_t index;

							// get original 16 cells
							v128_t origCellsVec = wasm_v128_load(gridRow1 + leftX);

							// process each cell along the tile row
							e = gridRow1[x + 1];
							if (x == 0) {
								// handle left edge of grid
								index = (gridRow1[x] << 12) | (e << 8) | (gridRow0[x] << 4) | gridRow2[x];
							} else {
								index = (gridRow1[x - 1] << 16) | (gridRow1[x] << 12) | (e << 8) | (gridRow0[x] << 4) | gridRow2[x];
							}
							uint8_t state = lookup[index];
							*(nextRow + x) = state;

							// next column
							x++;

							// handle middle cells
							while (x < rightX - 1) {
								// shift neighbourhood left
								n = gridRow0[x];
								e = gridRow1[x + 1];
								s = gridRow2[x];
								index = ((index << 4) & 1044480) | (e << 8) | (n << 4) | s;

								state = lookup[index];
								*(nextRow + x) = state;

								// next column
								x++;
							}

							// handle right edge
							n = gridRow0[x];
							if (x == width - 1) {
								e = 0;
							} else {
								e = *(gridRow1 + x + 1);
							}
							s = gridRow2[x];
							index = ((index << 4) & 1044480) | (e << 8) | (n << 4) | s;

							state = lookup[index];
							*(nextRow + x) = state;

							// load new row
							v128_t newCellsVec = wasm_v128_load(nextRow + leftX);

							// get original alive cells
							v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
							uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

							// get new alive cells
							v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
							uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// get new alive cells in correct order
							newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
							newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update population
							population += __builtin_popcount(newAlive);

							// check if any cell was alive in the source
							anyAlive |= origAlive;

							if (newAlive) {
								colOccupied |= newAlive;
								rowOccupied |= rowIndex;
							}

							// next row
							y++;
							rowIndex >>= 1;
							gridRow1 += colourGridWidth;
							nextRow += colourGridWidth;
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
					rightX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
				rightX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}

EMSCRIPTEN_KEEPALIVE
// compute RuleLoader lookup (4 bit states) next generation for von Neumann neighbourhood (row and cell level skip)
void nextGenerationRuleLoaderVNLookup4(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint16_t *const skipDirty,
	uint32_t *const skipState
) {
	// busy fallback: when most rows of the occupied tiles had to be computed in the last measured generation, the skip
	// bookkeeping costs more than it saves, so the plain kernel runs for skipState[6] generations; the skip state is then
	// rebuilt from scratch (skipState[0] no longer matches the counter) and the generation after the rebuild is measured again
	// skipState[6]: plain generations left, skipState[7]: current fallback length (doubles while the pattern stays busy)
	// an invalidation (skipState[0] = 0xffffffff) or a grid size change cancels a fallback in progress
	if (skipState[6] && skipState[0] != 0xffffffff && skipState[4] == width && skipState[5] == height) {
		skipState[6]--;
		nextGenerationRuleLoaderVNLookup4Plain(colourGrid, nextColourGrid, colourGridWidth, tileGrid16, nextTileGrid16, colourTileHistoryGrid,
			tileGridWidth, tileGridSize, diedGrid, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, lookup,
			width, height, ySize, tileRows, tileCols, blankTileRow, blankTileRowWidth, blankColourRow, counter, bottomRightSet, bottomSet,
			topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, shared);
		return;
	}
	skipState[6] = 0;


	// if the next state of a cell whose neighbourhood is entirely state 0 is 0, then any 16 cell row segment with no
	// non-zero cells in or around it can be skipped
	const uint32_t skipEmpty = (lookup[0] == 0);

	// change-driven tile skip
	// a cell's next state depends only on its von Neumann neighbourhood, so a tile whose cells and edge neighbours did not
	// change in the previous generation cannot change in this one; its cells are then already correct in the destination
	// buffer (which holds the previous generation) so nothing is written, and its bookkeeping is replayed from a cache
	// cell granularity: only the cells whose von Neumann neighbourhood changed are computed
	// skipDirty: 2 * tileRows * tileCols uint16, two dirty maps used alternately by counter parity; each entry is a
	// 16 bit mask of the tile's rows that may change (bit r = row r)
	// skipState: SKIP_HEADER words, then 3 words per tile (only the start is used: the last combined totals, see below), then
	// SKIP_GROUP_WORDS words per 16 tile group, then 8 words per tile (16 uint16 row alive masks), then 2 x 8 words per
	// tile (two maps by counter parity: per row a 16 bit mask of the cells that may change, bit i = column i; a dirty
	// row with an empty mask means the whole row), then 4 words per tile of tile contributions (see below)
	// header: [0] expected counter, [1] [2] [3] rule and kernel identity, [4] width, [5] height, [6] [7] busy fallback
	// to invalidate after any external change to the grid (edit, paste, reset, undo, wrap) set skipState[0] = 0xffffffff;
	// to mark cells instead, set the rows' bits in the map the next generation reads (skipDirty + (counter & 1) * tiles)
	// and clear or fill the rows' cell masks (0 or 0xffff = whole row)
	const uint32_t numTiles = tileRows * tileCols;
	// row granularity: each tile's dirty entry is a 16 bit mask of the rows that may change (bit r = row r of the tile)
	uint16_t *const dirtyCur = skipDirty + (counter & 1) * numTiles;
	uint16_t *const dirtyNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	// the 3 words per tile after the header hold the last combined totals, reused while no tile's occupancy changes:
	// [0] generations without an occupancy change (SKIP_STABLE = saved totals valid), [1] population, [2..5] bounding box,
	// then the tile grid they were made from, the next tile grid, and the column and row occupancy
	uint16_t *const lastTiles = (uint16_t *)(tileCache + 6), *const lastNext = lastTiles + tileGridSize;
	uint16_t *const lastCol = lastNext + tileGridSize, *const lastRow = lastCol + columnOccupiedWidth;
	uint32_t *const groupCache = tileCache + 3 * numTiles;
	// per tile, per row: the row's alive bits (in colOccupied order) when it was last computed
	uint16_t *const rowCache = (uint16_t *)(groupCache + tileGridSize * SKIP_GROUP_WORDS);
	// per tile, per row: a 16 bit mask of the cells (bit i = column i) that may change, in two maps used alternately;
	// a dirty row with an empty mask means the whole row (set from outside the iterator)
	uint16_t *const colMask = rowCache + numTiles * 16;
	uint16_t *const cmCur = colMask + (counter & 1) * numTiles * 16;
	uint16_t *const cmNext = colMask + ((counter & 1) ^ 1) * numTiles * 16;
	// per tile, what the tile contributed when it was last computed (an empty tile contributes nothing): population,
	// column and row occupancy, and its bits in the group's next tile set, the groups below and above, and spill flags
	// (4 words per tile after the cell masks: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words in all)
	uint32_t *const tPop = (uint32_t *)(colMask + 2 * numTiles * 16);
	uint16_t *const tCol = (uint16_t *)(tPop + numTiles), *const tRow = tCol + numTiles, *const tNext = tRow + numTiles;
	uint16_t *const tBelow = tNext + numTiles, *const tAbove = tBelow + numTiles;
	uint8_t *const tSpill = (uint8_t *)(tAbove + numTiles);

	// per row of tiles, which groups have a marked tile (bit tw = group tw), in two maps used alternately (after the tile
	// contributions: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words from the start, 4 words per tile row)
	uint64_t *const groupMarks = (uint64_t *)(tileCache + 31 * numTiles + SKIP_GROUP_WORDS * tileGridSize);
	uint64_t *const gmCur = groupMarks + (counter & 1) * tileRows;
	uint64_t *const gmNext = groupMarks + ((counter & 1) ^ 1) * tileRows;

	uint32_t fresh = 0, work8 = 0, occRows = 0;
	if (skipState[0] != counter || skipState[1] != (uint32_t)lookup || skipState[2] != 14u || skipState[3] != 0u || skipState[4] != width || skipState[5] != height) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		fresh = 1;
		memset(dirtyCur, 0xff, numTiles * sizeof(*dirtyCur));
		memset(gmCur, 0xff, tileRows * sizeof(*gmCur));
		memset(gmNext, 0, tileRows * sizeof(*gmNext));
		// tiles outside the tile set are empty, so a zeroed tile cache is right for every tile not computed in this
		// generation (a stale entry would be replayed if such a tile later joined the tile set without changing)
		memset(tileCache, 0, 3 * numTiles * sizeof(*tileCache));
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		memset(rowCache, 0, numTiles * 16 * sizeof(*rowCache));
		memset(dirtyNext, 0, numTiles * sizeof(*dirtyNext));
		memset(colMask, 0, 2 * numTiles * 16 * sizeof(*colMask));
		memset(tPop, 0, 4 * numTiles * sizeof(*tPop));
		skipState[1] = (uint32_t)lookup;
		skipState[2] = 14u;
		skipState[3] = 0u;
		skipState[4] = width;
		skipState[5] = height;
	}
	// (the current maps are cleared as they are consumed, so the next maps start empty)

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0, anyDied = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// the totals can be reused if the tile grid is the one they were made from and no tile's occupancy changes below
	// (once settled the tile grids cannot have changed so there is no need to check)
	const uint32_t settled = tileCache[0] == SKIP_SETTLED;
	const uint32_t sameTiles = settled || (tileCache[0] >= SKIP_STABLE && !memcmp(tileGrid, lastTiles, tileGridSize * sizeof(*tileGrid)));
	uint32_t occupancyChanged = 0;

	// if they cannot be reused then the totals are made in the first pass
	if (!sameTiles) {
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
	}

	// first pass: compute the cells that may change, and update the cached contributions of any tile whose occupancy changed
	uint32_t bottomY = 0;
	for (uint32_t th = 0; th < tileRows; th++) {
		uint16_t *const tileRow = tileGrid + th * tileGridWidth;
		const uint64_t marks = gmCur[th];
		gmCur[th] = 0;
		if (sameTiles) {
			// nothing to do for a row with no marked tile
			if (!marks) {
				bottomY += ySize;
				continue;
			}
		}
		uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *const diedRow = diedGrid + th * tileGridWidth;
		// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
		uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
		uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// (with an unchanged tile grid only the marked groups need looking at)
			if (sameTiles && !((marks >> tw) & 1)) continue;
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const uint16_t *const gd = dirtyCur + groupTile;
			const v128_t gdLo = wasm_v128_load(gd), gdHi = wasm_v128_load(gd + 8);
			const uint32_t gdirty = wasm_v128_any_true(wasm_v128_or(gdLo, gdHi));
			// (with an unchanged tile grid every group's cache is up to date unless one of its tiles is marked)
			if (!gdirty && sameTiles) continue;

			const uint32_t tiles = tileRow[tw];
			if (!(tiles | gdirty)) {
				// empty group
				diedRow[tw] = 0;
				continue;
			}

			// group cache: [0] valid, [1] tiles word, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
			const uint32_t cached = gc[0] && gc[1] == tiles;
			if (gdirty || (tiles && !cached)) {
				const uint32_t laneDirty = wasm_i16x8_bitmask(wasm_i16x8_ne(gdLo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(gdHi, zeroVec)) << 8);
				const uint32_t dirtyBits = __builtin_bitreverse32(laneDirty) >> 16;
				uint32_t diedTiles = 0, groupChanged = 0;
				occRows += 16 * __builtin_popcount(tiles);

				// compute each tile of the set that may change (tile bit b is lane 15 - b)
				for (uint32_t work = tiles & dirtyBits; work; work &= work - 1) {
					const int32_t bit = __builtin_ctz(work);
					const uint32_t tx = (tw << 4) + (15 - bit), leftX = tx * xSize;
					const uint32_t ti = groupTile + (15 - bit);
					const uint32_t dmask = dirtyCur[ti];
					uint16_t *const rc = rowCache + 16 * ti;
					uint16_t *const cmTile = cmCur + 16 * ti;
					uint32_t anyAlive = 0, tileChanged = 0;
	
					// compute only the dirty rows
					for (uint32_t dm2 = dmask; dm2; dm2 &= dm2 - 1) {
						const uint32_t r = __builtin_ctz(dm2);
						const uint32_t y = bottomY + r;
						const uint8_t *const r1 = grid + y * colourGridWidth + leftX;
						const uint8_t *const r0 = (y > 0) ? r1 - colourGridWidth : blankColourRow + leftX;
						const uint8_t *const r2 = (y < height - 1) ? r1 + colourGridWidth : blankColourRow + leftX;
						uint8_t *const nr = nextGrid + y * colourGridWidth + leftX;
						uint32_t cm = cmTile[r], rowChg = 0, wholeRow = 1;

						if (cm && __builtin_popcount(cm) <= 6) {
							// only the cells whose neighbourhood changed; the others already hold their value
							uint32_t flips = 0;
							work8 += 4;
							do {
								const uint32_t i = __builtin_ctz(cm);
								cm &= cm - 1;
								const uint32_t n = r0[i], s = r2[i], c = r1[i];
								const uint32_t w = (leftX + i) ? r1[(int32_t)i - 1] : 0, e = (leftX + i + 1 < width) ? r1[i + 1] : 0;
								const uint32_t v = lookup[(w << 16) | (c << 12) | (e << 8) | (n << 4) | s];
								nr[i] = (uint8_t)v;
								rowChg |= (uint32_t)(v != c) << i;
								flips |= (uint32_t)(!v != !c);
							} while (cm);
							// the row's occupancy, births and deaths only need work if a cell went to or from state 0
							wholeRow = flips;
						} else {
							const v128_t origCellsVec = wasm_v128_load(r1);
							work8 += 10;
							const uint32_t westCell = leftX ? r1[-1] : 0, eastCell = (leftX + 16 < width) ? r1[16] : 0;
							if (skipEmpty && !((westCell | eastCell) || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(wasm_v128_load(r0), origCellsVec), wasm_v128_load(r2))))) {
								// every cell's neighbourhood is all zero so every next state is zero
								wasm_v128_store(nr, zeroVec);
							} else {
								// 16 independent cell computations, fully unrolled so they overlap
								uint32_t w = westCell, c = r1[0];
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) {
									const uint32_t n = r0[i], s = r2[i], e = (i < 15) ? r1[i + 1] : eastCell;
									nr[i] = lookup[(w << 16) | (c << 12) | (e << 8) | (n << 4) | s];
									w = c;
									c = e;
								}
							}
							rowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), origCellsVec));
						}

						// note any change in this row of the tile
						if (rowChg) {
							// von Neumann: a changed cell affects itself, its east and west neighbours (this row) and the
							// cells directly above and below
							uint16_t *const cn = cmNext + 16 * ti;
							uint32_t dn = 1u << r;
							cn[r] |= (uint16_t)(rowChg | (rowChg << 1) | (rowChg >> 1));
							if (r > 0) { dn |= 1u << (r - 1); cn[r - 1] |= (uint16_t)rowChg; }
							else if (th > 0) { dirtyNext[ti - tileCols] |= 0x8000; gmNext[th - 1] |= 1ull << tw; cmNext[16 * (ti - tileCols) + 15] |= (uint16_t)rowChg; }
							if (r < 15) { dn |= 1u << (r + 1); cn[r + 1] |= (uint16_t)rowChg; }
							else if (th < tileRows - 1) { dirtyNext[ti + tileCols] |= 1; gmNext[th + 1] |= 1ull << tw; cmNext[16 * (ti + tileCols)] |= (uint16_t)rowChg; }
							dirtyNext[ti] |= (uint16_t)dn; gmNext[th] |= 1ull << tw;
							if ((rowChg & 1) && tx > 0) { dirtyNext[ti - 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx - 1) >> 4); cmNext[16 * (ti - 1) + r] |= 0x8000; }
							if ((rowChg & 0x8000) && tx < tileCols - 1) { dirtyNext[ti + 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx + 1) >> 4); cmNext[16 * (ti + 1) + r] |= 1; }
						}

						if (wholeRow) {
							// get original and new alive cells
							const uint32_t origAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(r1), zeroVec));
							const uint32_t newAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), zeroVec));
							// cached in column occupied order
							const uint32_t newOcc = __builtin_bitreverse32(newAlive) >> 16;

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// does the tile's occupancy change?
							tileChanged |= (origAlive ^ newAlive) | (newOcc ^ rc[r]);
							rc[r] = (uint16_t)newOcc;

							// check if any cell was alive in the source (rows without a change of occupancy cannot decide this)
							anyAlive |= origAlive;
						}
					}

					// consumed: clear this tile's marks in the current maps
					dirtyCur[ti] = 0;
					wasm_v128_store(cmTile, zeroVec);
					wasm_v128_store(cmTile + 8, zeroVec);

					if (tileChanged) {
						uint32_t nextTiles = 0, belowNextTiles = 0, aboveNextTiles = 0, gSpill = 0;
						uint32_t colOccupied = 0, rowOccupied = 0, neighbours = 0, tilePop = 0;
						groupChanged = 1;
						// the tile's bookkeeping from its 16 cached rows
						{
							const v128_t lo = wasm_v128_load(rc), hi = wasm_v128_load(rc + 8);
							const v128_t pc = wasm_i8x16_add(wasm_i8x16_popcnt(lo), wasm_i8x16_popcnt(hi));
							const v128_t p32 = wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(pc));
							tilePop = wasm_u32x4_extract_lane(p32, 0) + wasm_u32x4_extract_lane(p32, 1) + wasm_u32x4_extract_lane(p32, 2) + wasm_u32x4_extract_lane(p32, 3);
							const v128_t o = wasm_v128_or(lo, hi);
							uint64_t o64 = wasm_u64x2_extract_lane(o, 0) | wasm_u64x2_extract_lane(o, 1);
							o64 |= o64 >> 32; o64 |= o64 >> 16;
							colOccupied = (uint32_t)o64 & 0xffff;
							const uint32_t occ = wasm_i16x8_bitmask(wasm_i16x8_ne(lo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(hi, zeroVec)) << 8);
							rowOccupied = __builtin_bitreverse32(occ) >> 16;
						}

						tPop[ti] = tilePop;
						// the tile's column and row occupied cells
						tCol[ti] = (uint16_t)colOccupied;
						tRow[ti] = (uint16_t)rowOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// the tile's contribution to the group's next tile sets
						tNext[ti] = (uint16_t)nextTiles;
						tBelow[ti] = (uint16_t)belowNextTiles;
						tAbove[ti] = (uint16_t)aboveNextTiles;
						tSpill[ti] = (uint8_t)gSpill;
					}
				}

				// drop marks on tiles of the group outside the tile set (they are not computed)
				for (uint32_t out = dirtyBits & ~tiles; out; out &= out - 1) {
					const uint32_t t2 = groupTile + (15 - __builtin_ctz(out));
					dirtyCur[t2] = 0; wasm_v128_store(cmCur + 16 * t2, zeroVec); wasm_v128_store(cmCur + 16 * t2 + 8, zeroVec);
				}

				if (groupChanged || (tiles && !cached)) {
					occupancyChanged = 1;
					// combine the contributions of the tiles in the set (lane k is tile bit 15 - k)
					const v128_t tilesVec = wasm_i16x8_splat((int16_t)tiles);
					const v128_t laneLo = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(32768, 16384, 8192, 4096, 2048, 1024, 512, 256)), zeroVec);
					const v128_t laneHi = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(128, 64, 32, 16, 8, 4, 2, 1)), zeroVec);
					#define LV_OR16(arr) ({ const v128_t o_ = wasm_v128_or(wasm_v128_and(wasm_v128_load((arr) + groupTile), laneLo), wasm_v128_and(wasm_v128_load((arr) + groupTile + 8), laneHi)); \
						const v128_t o2_ = wasm_v128_or(o_, wasm_i32x4_shuffle(o_, o_, 2, 3, 0, 1)); const v128_t o3_ = wasm_v128_or(o2_, wasm_i32x4_shuffle(o2_, o2_, 1, 0, 3, 2)); \
						(uint32_t)(wasm_u16x8_extract_lane(o3_, 0) | wasm_u16x8_extract_lane(o3_, 1)); })
					const uint32_t nextTiles = LV_OR16(tNext), belowNextTiles = LV_OR16(tBelow), aboveNextTiles = LV_OR16(tAbove), gRow = LV_OR16(tRow);
					#undef LV_OR16
					const v128_t gColLo = wasm_v128_and(wasm_v128_load(tCol + groupTile), laneLo), gColHi = wasm_v128_and(wasm_v128_load(tCol + groupTile + 8), laneHi);
					uint32_t gPop, gSpill;
					{
						const v128_t m0 = wasm_i32x4_extend_low_i16x8(laneLo), m1 = wasm_i32x4_extend_high_i16x8(laneLo), m2 = wasm_i32x4_extend_low_i16x8(laneHi), m3 = wasm_i32x4_extend_high_i16x8(laneHi);
						v128_t p = wasm_i32x4_add(wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile), m0), wasm_v128_and(wasm_v128_load(tPop + groupTile + 4), m1)),
							wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile + 8), m2), wasm_v128_and(wasm_v128_load(tPop + groupTile + 12), m3)));
						p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 2, 3, 0, 1)); p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 1, 0, 3, 2));
						gPop = wasm_u32x4_extract_lane(p, 0);
						v128_t sp = wasm_v128_and(wasm_v128_load(tSpill + groupTile), wasm_i8x16_narrow_i16x8(laneLo, laneHi));
						sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 2, 3, 0, 1)); sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 1, 0, 3, 2));
						const uint32_t s4 = wasm_u32x4_extract_lane(sp, 0);
						gSpill = (s4 | (s4 >> 8) | (s4 >> 16) | (s4 >> 24)) & 0xff;
					}

					gc[0] = 1; gc[1] = tiles; gc[2] = gPop; gc[3] = gRow; gc[4] = nextTiles; gc[5] = belowNextTiles;
					gc[6] = aboveNextTiles; gc[7] = gSpill; gc[8] = diedTiles;
					wasm_v128_store(gc + 9, gColLo); wasm_v128_store(gc + 13, gColHi);
				}
			}

			// add the group to the totals
			if (!sameTiles) {
				if (tiles) anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
				else diedRow[tw] = 0;
			}
		}

		// next tile rows
		bottomY += ySize;
	}

	if (!sameTiles) {
		// the totals were made in the first pass
	} else if (!occupancyChanged) {
		// every tile contributes what it did last time: so do the totals (and no tile died)
		if (!settled) {
			memcpy(nextTileGrid, lastNext, tileGridSize * sizeof(*nextTileGrid));
			memset(diedGrid, 0, tileGridSize * sizeof(*diedGrid));
		}
		memcpy(columnOccupied16, lastCol, columnOccupiedWidth * sizeof(*columnOccupied16));
		memcpy(rowOccupied16, lastRow, rowOccupiedWidth * sizeof(*rowOccupied16));
		population = tileCache[1];
	} else {
		// second pass: combine the cached contributions of every group
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *const tileRow = tileGrid + th * tileGridWidth;
			uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
			uint16_t *const diedRow = diedGrid + th * tileGridWidth;
			// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
			uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
			uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
				if (!tileRow[tw]) { diedRow[tw] = 0; continue; }
				anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
			}
		}
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died (if any did)
	if (anyDied) {
		clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);
	}

	// set the history tile grid to the colour tile grid (once settled it already includes both)
	if (!settled || occupancyChanged) {
		uint32_t y = 0;
		for (; y + 8 <= tileGridSize; y += 8) {
			wasm_v128_store(colourTileHistoryGrid + y, wasm_v128_or(wasm_v128_load(colourTileHistoryGrid + y), wasm_v128_or(wasm_v128_load(tileGrid + y), wasm_v128_load(nextTileGrid + y))));
		}
		for (; y < tileGridSize; y++) colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// decide whether to fall back to the plain kernel (never on a rebuild generation, where every row is computed):
	// work8 is the measured cost of the rows computed, in eighths of a plain kernel row (4 for a row with a few cells to
	// compute, 10 for a whole row), so fall back when it is more than the plain kernel's cost, which is every occupied row
	if (!fresh) {
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			// only the groups that were not skipped have been counted so far: count them all
			occRows = 0;
			for (uint32_t i = 0; i < tileGridSize; i++) occRows += 16 * __builtin_popcount(tileGrid[i]);
		}
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			skipState[7] = skipState[7] ? (skipState[7] < SKIP_BUSY_MAX ? skipState[7] * 2 : SKIP_BUSY_MAX) : SKIP_BUSY_START;
			skipState[6] = skipState[7];
		} else {
			skipState[7] = 0;
		}
	}

	// return data to JS
	skipState[0] = counter + 1;

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	if (sameTiles && !occupancyChanged) {
		for (uint32_t i = 0; i < 4; i++) shared[i] = tileCache[2 + i];
		if (tileCache[0] < SKIP_SETTLED) tileCache[0]++;
	} else {
		(void) updateBoundingBoxSIMD(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
		// save the totals once occupancy has been stable for a few generations: while it keeps changing they would not be
		// reused, and saving them would cost more than it gains
		tileCache[0] = occupancyChanged ? 0 : (tileCache[0] < SKIP_STABLE ? tileCache[0] + 1 : SKIP_STABLE);
		if (tileCache[0] == SKIP_STABLE) {
			tileCache[1] = population;
			for (uint32_t i = 0; i < 4; i++) tileCache[2 + i] = shared[i];
			memcpy(lastTiles, tileGrid, tileGridSize * sizeof(*lastTiles));
			memcpy(lastNext, nextTileGrid, tileGridSize * sizeof(*lastNext));
			memcpy(lastCol, columnOccupied16, columnOccupiedWidth * sizeof(*lastCol));
			memcpy(lastRow, rowOccupied16, rowOccupiedWidth * sizeof(*lastRow));
		}
	}
}


// plain RuleLoaderVNLookup5 kernel (no skip), used by the row skip kernel for busy generations
static void nextGenerationRuleLoaderVNLookup5Plain(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared
) {
	uint32_t e, n, s;

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// switch buffers each generation
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;
		uint32_t rightX = leftX + xSize;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t y = bottomY;
						uint32_t rowIndex = 32768;

						// process each row of the tile
						uint8_t *gridRow1 = grid + bottomY * colourGridWidth;
						uint8_t *nextRow = nextGrid + bottomY * colourGridWidth;

						while (y < topY) {
							uint8_t *gridRow0 = blankColourRow;
							uint8_t *gridRow2 = blankColourRow;

							// deal with bottom row of the grid
							if (y > 0) {
								gridRow0 = gridRow1 - colourGridWidth;
							}
							// deal with top row of the grid
							if (y < height - 1) {
								gridRow2 = gridRow1 + colourGridWidth;
							}

							// process each column in the row
							uint32_t x = leftX;
							uint32_t index;

							// get original 16 cells
							v128_t origCellsVec = wasm_v128_load(gridRow1 + leftX);

							// process each cell along the tile row
							e = gridRow1[x + 1];
							if (x == 0) {
								// handle left edge of grid
								index = (gridRow1[x] << 15) | (e << 10) | (gridRow0[x] << 5) | gridRow2[x];
							} else {
								index = (gridRow1[x - 1] << 20) | (gridRow1[x] << 15) | (e << 10) | (gridRow0[x] << 5) | gridRow2[x];
							}
							uint8_t state = lookup[index];
							*(nextRow + x) = state;

							// next column
							x++;

							// handle middle cells
							while (x < rightX - 1) {
								// shift neighbourhood left
								n = gridRow0[x];
								e = gridRow1[x + 1];
								s = gridRow2[x];
								index = ((index << 5) & 33521664) | (e << 10) | (n << 5) | s;

								state = lookup[index];
								*(nextRow + x) = state;

								// next column
								x++;
							}

							// handle right edge
							n = gridRow0[x];
							if (x == width - 1) {
								e = 0;
							} else {
								e = *(gridRow1 + x + 1);
							}
							s = gridRow2[x];
							index = ((index << 5) & 33521664) | (e << 10) | (n << 5) | s;

							state = lookup[index];
							*(nextRow + x) = state;

							// load new row
							v128_t newCellsVec = wasm_v128_load(nextRow + leftX);

							// get original alive cells
							v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
							uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

							// get new alive cells
							v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
							uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// get new alive cells in correct order
							newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
							newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update population
							population += __builtin_popcount(newAlive);

							// check if any cell was alive in the source
							anyAlive |= origAlive;

							if (newAlive) {
								colOccupied |= newAlive;
								rowOccupied |= rowIndex;
							}

							// next row
							y++;
							rowIndex >>= 1;
							gridRow1 += colourGridWidth;
							nextRow += colourGridWidth;
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
					rightX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
				rightX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}

EMSCRIPTEN_KEEPALIVE
// compute RuleLoader lookup (5 bit states) next generation for von Neumann neighbourhood (row and cell level skip)
void nextGenerationRuleLoaderVNLookup5(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint16_t *const skipDirty,
	uint32_t *const skipState
) {
	// busy fallback: when most rows of the occupied tiles had to be computed in the last measured generation, the skip
	// bookkeeping costs more than it saves, so the plain kernel runs for skipState[6] generations; the skip state is then
	// rebuilt from scratch (skipState[0] no longer matches the counter) and the generation after the rebuild is measured again
	// skipState[6]: plain generations left, skipState[7]: current fallback length (doubles while the pattern stays busy)
	// an invalidation (skipState[0] = 0xffffffff) or a grid size change cancels a fallback in progress
	if (skipState[6] && skipState[0] != 0xffffffff && skipState[4] == width && skipState[5] == height) {
		skipState[6]--;
		nextGenerationRuleLoaderVNLookup5Plain(colourGrid, nextColourGrid, colourGridWidth, tileGrid16, nextTileGrid16, colourTileHistoryGrid,
			tileGridWidth, tileGridSize, diedGrid, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, lookup,
			width, height, ySize, tileRows, tileCols, blankTileRow, blankTileRowWidth, blankColourRow, counter, bottomRightSet, bottomSet,
			topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, shared);
		return;
	}
	skipState[6] = 0;


	// if the next state of a cell whose neighbourhood is entirely state 0 is 0, then any 16 cell row segment with no
	// non-zero cells in or around it can be skipped
	const uint32_t skipEmpty = (lookup[0] == 0);

	// change-driven tile skip
	// a cell's next state depends only on its von Neumann neighbourhood, so a tile whose cells and edge neighbours did not
	// change in the previous generation cannot change in this one; its cells are then already correct in the destination
	// buffer (which holds the previous generation) so nothing is written, and its bookkeeping is replayed from a cache
	// cell granularity: only the cells whose von Neumann neighbourhood changed are computed
	// skipDirty: 2 * tileRows * tileCols uint16, two dirty maps used alternately by counter parity; each entry is a
	// 16 bit mask of the tile's rows that may change (bit r = row r)
	// skipState: SKIP_HEADER words, then 3 words per tile (only the start is used: the last combined totals, see below), then
	// SKIP_GROUP_WORDS words per 16 tile group, then 8 words per tile (16 uint16 row alive masks), then 2 x 8 words per
	// tile (two maps by counter parity: per row a 16 bit mask of the cells that may change, bit i = column i; a dirty
	// row with an empty mask means the whole row), then 4 words per tile of tile contributions (see below)
	// header: [0] expected counter, [1] [2] [3] rule and kernel identity, [4] width, [5] height, [6] [7] busy fallback
	// to invalidate after any external change to the grid (edit, paste, reset, undo, wrap) set skipState[0] = 0xffffffff;
	// to mark cells instead, set the rows' bits in the map the next generation reads (skipDirty + (counter & 1) * tiles)
	// and clear or fill the rows' cell masks (0 or 0xffff = whole row)
	const uint32_t numTiles = tileRows * tileCols;
	// row granularity: each tile's dirty entry is a 16 bit mask of the rows that may change (bit r = row r of the tile)
	uint16_t *const dirtyCur = skipDirty + (counter & 1) * numTiles;
	uint16_t *const dirtyNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	// the 3 words per tile after the header hold the last combined totals, reused while no tile's occupancy changes:
	// [0] generations without an occupancy change (SKIP_STABLE = saved totals valid), [1] population, [2..5] bounding box,
	// then the tile grid they were made from, the next tile grid, and the column and row occupancy
	uint16_t *const lastTiles = (uint16_t *)(tileCache + 6), *const lastNext = lastTiles + tileGridSize;
	uint16_t *const lastCol = lastNext + tileGridSize, *const lastRow = lastCol + columnOccupiedWidth;
	uint32_t *const groupCache = tileCache + 3 * numTiles;
	// per tile, per row: the row's alive bits (in colOccupied order) when it was last computed
	uint16_t *const rowCache = (uint16_t *)(groupCache + tileGridSize * SKIP_GROUP_WORDS);
	// per tile, per row: a 16 bit mask of the cells (bit i = column i) that may change, in two maps used alternately;
	// a dirty row with an empty mask means the whole row (set from outside the iterator)
	uint16_t *const colMask = rowCache + numTiles * 16;
	uint16_t *const cmCur = colMask + (counter & 1) * numTiles * 16;
	uint16_t *const cmNext = colMask + ((counter & 1) ^ 1) * numTiles * 16;
	// per tile, what the tile contributed when it was last computed (an empty tile contributes nothing): population,
	// column and row occupancy, and its bits in the group's next tile set, the groups below and above, and spill flags
	// (4 words per tile after the cell masks: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words in all)
	uint32_t *const tPop = (uint32_t *)(colMask + 2 * numTiles * 16);
	uint16_t *const tCol = (uint16_t *)(tPop + numTiles), *const tRow = tCol + numTiles, *const tNext = tRow + numTiles;
	uint16_t *const tBelow = tNext + numTiles, *const tAbove = tBelow + numTiles;
	uint8_t *const tSpill = (uint8_t *)(tAbove + numTiles);

	// per row of tiles, which groups have a marked tile (bit tw = group tw), in two maps used alternately (after the tile
	// contributions: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words from the start, 4 words per tile row)
	uint64_t *const groupMarks = (uint64_t *)(tileCache + 31 * numTiles + SKIP_GROUP_WORDS * tileGridSize);
	uint64_t *const gmCur = groupMarks + (counter & 1) * tileRows;
	uint64_t *const gmNext = groupMarks + ((counter & 1) ^ 1) * tileRows;

	uint32_t fresh = 0, work8 = 0, occRows = 0;
	if (skipState[0] != counter || skipState[1] != (uint32_t)lookup || skipState[2] != 15u || skipState[3] != 0u || skipState[4] != width || skipState[5] != height) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		fresh = 1;
		memset(dirtyCur, 0xff, numTiles * sizeof(*dirtyCur));
		memset(gmCur, 0xff, tileRows * sizeof(*gmCur));
		memset(gmNext, 0, tileRows * sizeof(*gmNext));
		// tiles outside the tile set are empty, so a zeroed tile cache is right for every tile not computed in this
		// generation (a stale entry would be replayed if such a tile later joined the tile set without changing)
		memset(tileCache, 0, 3 * numTiles * sizeof(*tileCache));
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		memset(rowCache, 0, numTiles * 16 * sizeof(*rowCache));
		memset(dirtyNext, 0, numTiles * sizeof(*dirtyNext));
		memset(colMask, 0, 2 * numTiles * 16 * sizeof(*colMask));
		memset(tPop, 0, 4 * numTiles * sizeof(*tPop));
		skipState[1] = (uint32_t)lookup;
		skipState[2] = 15u;
		skipState[3] = 0u;
		skipState[4] = width;
		skipState[5] = height;
	}
	// (the current maps are cleared as they are consumed, so the next maps start empty)

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0, anyDied = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// the totals can be reused if the tile grid is the one they were made from and no tile's occupancy changes below
	// (once settled the tile grids cannot have changed so there is no need to check)
	const uint32_t settled = tileCache[0] == SKIP_SETTLED;
	const uint32_t sameTiles = settled || (tileCache[0] >= SKIP_STABLE && !memcmp(tileGrid, lastTiles, tileGridSize * sizeof(*tileGrid)));
	uint32_t occupancyChanged = 0;

	// if they cannot be reused then the totals are made in the first pass
	if (!sameTiles) {
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
	}

	// first pass: compute the cells that may change, and update the cached contributions of any tile whose occupancy changed
	uint32_t bottomY = 0;
	for (uint32_t th = 0; th < tileRows; th++) {
		uint16_t *const tileRow = tileGrid + th * tileGridWidth;
		const uint64_t marks = gmCur[th];
		gmCur[th] = 0;
		if (sameTiles) {
			// nothing to do for a row with no marked tile
			if (!marks) {
				bottomY += ySize;
				continue;
			}
		}
		uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *const diedRow = diedGrid + th * tileGridWidth;
		// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
		uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
		uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// (with an unchanged tile grid only the marked groups need looking at)
			if (sameTiles && !((marks >> tw) & 1)) continue;
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const uint16_t *const gd = dirtyCur + groupTile;
			const v128_t gdLo = wasm_v128_load(gd), gdHi = wasm_v128_load(gd + 8);
			const uint32_t gdirty = wasm_v128_any_true(wasm_v128_or(gdLo, gdHi));
			// (with an unchanged tile grid every group's cache is up to date unless one of its tiles is marked)
			if (!gdirty && sameTiles) continue;

			const uint32_t tiles = tileRow[tw];
			if (!(tiles | gdirty)) {
				// empty group
				diedRow[tw] = 0;
				continue;
			}

			// group cache: [0] valid, [1] tiles word, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
			const uint32_t cached = gc[0] && gc[1] == tiles;
			if (gdirty || (tiles && !cached)) {
				const uint32_t laneDirty = wasm_i16x8_bitmask(wasm_i16x8_ne(gdLo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(gdHi, zeroVec)) << 8);
				const uint32_t dirtyBits = __builtin_bitreverse32(laneDirty) >> 16;
				uint32_t diedTiles = 0, groupChanged = 0;
				occRows += 16 * __builtin_popcount(tiles);

				// compute each tile of the set that may change (tile bit b is lane 15 - b)
				for (uint32_t work = tiles & dirtyBits; work; work &= work - 1) {
					const int32_t bit = __builtin_ctz(work);
					const uint32_t tx = (tw << 4) + (15 - bit), leftX = tx * xSize;
					const uint32_t ti = groupTile + (15 - bit);
					const uint32_t dmask = dirtyCur[ti];
					uint16_t *const rc = rowCache + 16 * ti;
					uint16_t *const cmTile = cmCur + 16 * ti;
					uint32_t anyAlive = 0, tileChanged = 0;
	
					// compute only the dirty rows
					for (uint32_t dm2 = dmask; dm2; dm2 &= dm2 - 1) {
						const uint32_t r = __builtin_ctz(dm2);
						const uint32_t y = bottomY + r;
						const uint8_t *const r1 = grid + y * colourGridWidth + leftX;
						const uint8_t *const r0 = (y > 0) ? r1 - colourGridWidth : blankColourRow + leftX;
						const uint8_t *const r2 = (y < height - 1) ? r1 + colourGridWidth : blankColourRow + leftX;
						uint8_t *const nr = nextGrid + y * colourGridWidth + leftX;
						uint32_t cm = cmTile[r], rowChg = 0, wholeRow = 1;

						if (cm && __builtin_popcount(cm) <= 6) {
							// only the cells whose neighbourhood changed; the others already hold their value
							uint32_t flips = 0;
							work8 += 4;
							do {
								const uint32_t i = __builtin_ctz(cm);
								cm &= cm - 1;
								const uint32_t n = r0[i], s = r2[i], c = r1[i];
								const uint32_t w = (leftX + i) ? r1[(int32_t)i - 1] : 0, e = (leftX + i + 1 < width) ? r1[i + 1] : 0;
								const uint32_t v = lookup[(w << 20) | (c << 15) | (e << 10) | (n << 5) | s];
								nr[i] = (uint8_t)v;
								rowChg |= (uint32_t)(v != c) << i;
								flips |= (uint32_t)(!v != !c);
							} while (cm);
							// the row's occupancy, births and deaths only need work if a cell went to or from state 0
							wholeRow = flips;
						} else {
							const v128_t origCellsVec = wasm_v128_load(r1);
							work8 += 10;
							const uint32_t westCell = leftX ? r1[-1] : 0, eastCell = (leftX + 16 < width) ? r1[16] : 0;
							if (skipEmpty && !((westCell | eastCell) || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(wasm_v128_load(r0), origCellsVec), wasm_v128_load(r2))))) {
								// every cell's neighbourhood is all zero so every next state is zero
								wasm_v128_store(nr, zeroVec);
							} else {
								// 16 independent cell computations, fully unrolled so they overlap
								uint32_t w = westCell, c = r1[0];
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) {
									const uint32_t n = r0[i], s = r2[i], e = (i < 15) ? r1[i + 1] : eastCell;
									nr[i] = lookup[(w << 20) | (c << 15) | (e << 10) | (n << 5) | s];
									w = c;
									c = e;
								}
							}
							rowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), origCellsVec));
						}

						// note any change in this row of the tile
						if (rowChg) {
							// von Neumann: a changed cell affects itself, its east and west neighbours (this row) and the
							// cells directly above and below
							uint16_t *const cn = cmNext + 16 * ti;
							uint32_t dn = 1u << r;
							cn[r] |= (uint16_t)(rowChg | (rowChg << 1) | (rowChg >> 1));
							if (r > 0) { dn |= 1u << (r - 1); cn[r - 1] |= (uint16_t)rowChg; }
							else if (th > 0) { dirtyNext[ti - tileCols] |= 0x8000; gmNext[th - 1] |= 1ull << tw; cmNext[16 * (ti - tileCols) + 15] |= (uint16_t)rowChg; }
							if (r < 15) { dn |= 1u << (r + 1); cn[r + 1] |= (uint16_t)rowChg; }
							else if (th < tileRows - 1) { dirtyNext[ti + tileCols] |= 1; gmNext[th + 1] |= 1ull << tw; cmNext[16 * (ti + tileCols)] |= (uint16_t)rowChg; }
							dirtyNext[ti] |= (uint16_t)dn; gmNext[th] |= 1ull << tw;
							if ((rowChg & 1) && tx > 0) { dirtyNext[ti - 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx - 1) >> 4); cmNext[16 * (ti - 1) + r] |= 0x8000; }
							if ((rowChg & 0x8000) && tx < tileCols - 1) { dirtyNext[ti + 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx + 1) >> 4); cmNext[16 * (ti + 1) + r] |= 1; }
						}

						if (wholeRow) {
							// get original and new alive cells
							const uint32_t origAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(r1), zeroVec));
							const uint32_t newAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), zeroVec));
							// cached in column occupied order
							const uint32_t newOcc = __builtin_bitreverse32(newAlive) >> 16;

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// does the tile's occupancy change?
							tileChanged |= (origAlive ^ newAlive) | (newOcc ^ rc[r]);
							rc[r] = (uint16_t)newOcc;

							// check if any cell was alive in the source (rows without a change of occupancy cannot decide this)
							anyAlive |= origAlive;
						}
					}

					// consumed: clear this tile's marks in the current maps
					dirtyCur[ti] = 0;
					wasm_v128_store(cmTile, zeroVec);
					wasm_v128_store(cmTile + 8, zeroVec);

					if (tileChanged) {
						uint32_t nextTiles = 0, belowNextTiles = 0, aboveNextTiles = 0, gSpill = 0;
						uint32_t colOccupied = 0, rowOccupied = 0, neighbours = 0, tilePop = 0;
						groupChanged = 1;
						// the tile's bookkeeping from its 16 cached rows
						{
							const v128_t lo = wasm_v128_load(rc), hi = wasm_v128_load(rc + 8);
							const v128_t pc = wasm_i8x16_add(wasm_i8x16_popcnt(lo), wasm_i8x16_popcnt(hi));
							const v128_t p32 = wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(pc));
							tilePop = wasm_u32x4_extract_lane(p32, 0) + wasm_u32x4_extract_lane(p32, 1) + wasm_u32x4_extract_lane(p32, 2) + wasm_u32x4_extract_lane(p32, 3);
							const v128_t o = wasm_v128_or(lo, hi);
							uint64_t o64 = wasm_u64x2_extract_lane(o, 0) | wasm_u64x2_extract_lane(o, 1);
							o64 |= o64 >> 32; o64 |= o64 >> 16;
							colOccupied = (uint32_t)o64 & 0xffff;
							const uint32_t occ = wasm_i16x8_bitmask(wasm_i16x8_ne(lo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(hi, zeroVec)) << 8);
							rowOccupied = __builtin_bitreverse32(occ) >> 16;
						}

						tPop[ti] = tilePop;
						// the tile's column and row occupied cells
						tCol[ti] = (uint16_t)colOccupied;
						tRow[ti] = (uint16_t)rowOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// the tile's contribution to the group's next tile sets
						tNext[ti] = (uint16_t)nextTiles;
						tBelow[ti] = (uint16_t)belowNextTiles;
						tAbove[ti] = (uint16_t)aboveNextTiles;
						tSpill[ti] = (uint8_t)gSpill;
					}
				}

				// drop marks on tiles of the group outside the tile set (they are not computed)
				for (uint32_t out = dirtyBits & ~tiles; out; out &= out - 1) {
					const uint32_t t2 = groupTile + (15 - __builtin_ctz(out));
					dirtyCur[t2] = 0; wasm_v128_store(cmCur + 16 * t2, zeroVec); wasm_v128_store(cmCur + 16 * t2 + 8, zeroVec);
				}

				if (groupChanged || (tiles && !cached)) {
					occupancyChanged = 1;
					// combine the contributions of the tiles in the set (lane k is tile bit 15 - k)
					const v128_t tilesVec = wasm_i16x8_splat((int16_t)tiles);
					const v128_t laneLo = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(32768, 16384, 8192, 4096, 2048, 1024, 512, 256)), zeroVec);
					const v128_t laneHi = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(128, 64, 32, 16, 8, 4, 2, 1)), zeroVec);
					#define LV_OR16(arr) ({ const v128_t o_ = wasm_v128_or(wasm_v128_and(wasm_v128_load((arr) + groupTile), laneLo), wasm_v128_and(wasm_v128_load((arr) + groupTile + 8), laneHi)); \
						const v128_t o2_ = wasm_v128_or(o_, wasm_i32x4_shuffle(o_, o_, 2, 3, 0, 1)); const v128_t o3_ = wasm_v128_or(o2_, wasm_i32x4_shuffle(o2_, o2_, 1, 0, 3, 2)); \
						(uint32_t)(wasm_u16x8_extract_lane(o3_, 0) | wasm_u16x8_extract_lane(o3_, 1)); })
					const uint32_t nextTiles = LV_OR16(tNext), belowNextTiles = LV_OR16(tBelow), aboveNextTiles = LV_OR16(tAbove), gRow = LV_OR16(tRow);
					#undef LV_OR16
					const v128_t gColLo = wasm_v128_and(wasm_v128_load(tCol + groupTile), laneLo), gColHi = wasm_v128_and(wasm_v128_load(tCol + groupTile + 8), laneHi);
					uint32_t gPop, gSpill;
					{
						const v128_t m0 = wasm_i32x4_extend_low_i16x8(laneLo), m1 = wasm_i32x4_extend_high_i16x8(laneLo), m2 = wasm_i32x4_extend_low_i16x8(laneHi), m3 = wasm_i32x4_extend_high_i16x8(laneHi);
						v128_t p = wasm_i32x4_add(wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile), m0), wasm_v128_and(wasm_v128_load(tPop + groupTile + 4), m1)),
							wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile + 8), m2), wasm_v128_and(wasm_v128_load(tPop + groupTile + 12), m3)));
						p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 2, 3, 0, 1)); p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 1, 0, 3, 2));
						gPop = wasm_u32x4_extract_lane(p, 0);
						v128_t sp = wasm_v128_and(wasm_v128_load(tSpill + groupTile), wasm_i8x16_narrow_i16x8(laneLo, laneHi));
						sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 2, 3, 0, 1)); sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 1, 0, 3, 2));
						const uint32_t s4 = wasm_u32x4_extract_lane(sp, 0);
						gSpill = (s4 | (s4 >> 8) | (s4 >> 16) | (s4 >> 24)) & 0xff;
					}

					gc[0] = 1; gc[1] = tiles; gc[2] = gPop; gc[3] = gRow; gc[4] = nextTiles; gc[5] = belowNextTiles;
					gc[6] = aboveNextTiles; gc[7] = gSpill; gc[8] = diedTiles;
					wasm_v128_store(gc + 9, gColLo); wasm_v128_store(gc + 13, gColHi);
				}
			}

			// add the group to the totals
			if (!sameTiles) {
				if (tiles) anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
				else diedRow[tw] = 0;
			}
		}

		// next tile rows
		bottomY += ySize;
	}

	if (!sameTiles) {
		// the totals were made in the first pass
	} else if (!occupancyChanged) {
		// every tile contributes what it did last time: so do the totals (and no tile died)
		if (!settled) {
			memcpy(nextTileGrid, lastNext, tileGridSize * sizeof(*nextTileGrid));
			memset(diedGrid, 0, tileGridSize * sizeof(*diedGrid));
		}
		memcpy(columnOccupied16, lastCol, columnOccupiedWidth * sizeof(*columnOccupied16));
		memcpy(rowOccupied16, lastRow, rowOccupiedWidth * sizeof(*rowOccupied16));
		population = tileCache[1];
	} else {
		// second pass: combine the cached contributions of every group
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *const tileRow = tileGrid + th * tileGridWidth;
			uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
			uint16_t *const diedRow = diedGrid + th * tileGridWidth;
			// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
			uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
			uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
				if (!tileRow[tw]) { diedRow[tw] = 0; continue; }
				anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
			}
		}
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died (if any did)
	if (anyDied) {
		clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);
	}

	// set the history tile grid to the colour tile grid (once settled it already includes both)
	if (!settled || occupancyChanged) {
		uint32_t y = 0;
		for (; y + 8 <= tileGridSize; y += 8) {
			wasm_v128_store(colourTileHistoryGrid + y, wasm_v128_or(wasm_v128_load(colourTileHistoryGrid + y), wasm_v128_or(wasm_v128_load(tileGrid + y), wasm_v128_load(nextTileGrid + y))));
		}
		for (; y < tileGridSize; y++) colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// decide whether to fall back to the plain kernel (never on a rebuild generation, where every row is computed):
	// work8 is the measured cost of the rows computed, in eighths of a plain kernel row (4 for a row with a few cells to
	// compute, 10 for a whole row), so fall back when it is more than the plain kernel's cost, which is every occupied row
	if (!fresh) {
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			// only the groups that were not skipped have been counted so far: count them all
			occRows = 0;
			for (uint32_t i = 0; i < tileGridSize; i++) occRows += 16 * __builtin_popcount(tileGrid[i]);
		}
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			skipState[7] = skipState[7] ? (skipState[7] < SKIP_BUSY_MAX ? skipState[7] * 2 : SKIP_BUSY_MAX) : SKIP_BUSY_START;
			skipState[6] = skipState[7];
		} else {
			skipState[7] = 0;
		}
	}

	// return data to JS
	skipState[0] = counter + 1;

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	if (sameTiles && !occupancyChanged) {
		for (uint32_t i = 0; i < 4; i++) shared[i] = tileCache[2 + i];
		if (tileCache[0] < SKIP_SETTLED) tileCache[0]++;
	} else {
		(void) updateBoundingBoxSIMD(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
		// save the totals once occupancy has been stable for a few generations: while it keeps changing they would not be
		// reused, and saving them would cost more than it gains
		tileCache[0] = occupancyChanged ? 0 : (tileCache[0] < SKIP_STABLE ? tileCache[0] + 1 : SKIP_STABLE);
		if (tileCache[0] == SKIP_STABLE) {
			tileCache[1] = population;
			for (uint32_t i = 0; i < 4; i++) tileCache[2 + i] = shared[i];
			memcpy(lastTiles, tileGrid, tileGridSize * sizeof(*lastTiles));
			memcpy(lastNext, nextTileGrid, tileGridSize * sizeof(*lastNext));
			memcpy(lastCol, columnOccupied16, columnOccupiedWidth * sizeof(*lastCol));
			memcpy(lastRow, rowOccupied16, rowOccupiedWidth * sizeof(*lastRow));
		}
	}
}


// compute the next state of one cell for a RuleTable rule with Moore neighbourhood
static inline uint32_t ruleTableCellMoore(
	const uint32_t *const lut0, const uint32_t *const lut1, const uint32_t *const lut2, const uint32_t *const lut3, const uint32_t *const lut4,
	const uint32_t *const lut5, const uint32_t *const lut6, const uint32_t *const lut7, const uint32_t *const lut8,
	const uint8_t *const output, const uint32_t nCompressed,
	const uint32_t c, const uint32_t n, const uint32_t ne, const uint32_t e, const uint32_t se,
	const uint32_t s, const uint32_t sw, const uint32_t w, const uint32_t nw
) {
	const uint32_t *const lutc = lut0 + c * nCompressed;
	const uint32_t *const lutn = lut1 + n * nCompressed;
	const uint32_t *const lutne = lut2 + ne * nCompressed;
	const uint32_t *const lute = lut3 + e * nCompressed;
	const uint32_t *const lutse = lut4 + se * nCompressed;
	const uint32_t *const luts = lut5 + s * nCompressed;
	const uint32_t *const lutsw = lut6 + sw * nCompressed;
	const uint32_t *const lutw = lut7 + w * nCompressed;
	const uint32_t *const lutnw = lut8 + nw * nCompressed;

	for (uint32_t iRuleC = 0; iRuleC < nCompressed; iRuleC++) {
		uint32_t isMatch = lutc[iRuleC] & lutn[iRuleC];
		if (isMatch) {
			isMatch &= lutne[iRuleC] & lute[iRuleC];
			if (isMatch) {
				isMatch &= lutse[iRuleC] & luts[iRuleC];
				if (isMatch) {
					isMatch &= lutsw[iRuleC] & lutw[iRuleC] & lutnw[iRuleC];
					if (isMatch) {
						return output[(iRuleC << 5) + __builtin_ctz(isMatch)];
					}
				}
			}
		}
	}

	return c;
}

// plain RuleTableMoore kernel (no skip), used by the row skip kernel for busy generations
static void nextGenerationRuleTableMoorePlain(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint32_t *const lut,
	const uint32_t lutSize,
	uint8_t *const output,
	const uint32_t nCompressed,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared
) {
	uint32_t n, e, s, w, c, ne, nw, se, sw;

	// compute the offsets in the LUT array
	uint32_t nOffset = lutSize / 9;

	// get the pointers to the per neighbour LUTs
	uint32_t *const lut0 = lut;
	uint32_t *const lut1 = lut + nOffset;
	uint32_t *const lut2 = lut + nOffset * 2;
	uint32_t *const lut3 = lut + nOffset * 3;
	uint32_t *const lut4 = lut + nOffset * 4;
	uint32_t *const lut5 = lut + nOffset * 5;
	uint32_t *const lut6 = lut + nOffset * 6;
	uint32_t *const lut7 = lut + nOffset * 7;
	uint32_t *const lut8 = lut + nOffset * 8;

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;
		uint32_t rightX = leftX + xSize;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t y = bottomY;
						uint32_t rowIndex = 32768;

						// process each row of the tile
						uint8_t *gridRow1 = grid + bottomY * colourGridWidth;
						uint8_t *nextRow = nextGrid + bottomY * colourGridWidth;

						while (y < topY) {
							uint8_t *gridRow0 = blankColourRow;
							uint8_t *gridRow2 = blankColourRow;

							// deal with bottom row of the grid
							if (y > 0) {
								gridRow0 = gridRow1 - colourGridWidth;
							}
							// deal with top row of the grid
							if (y < height - 1) {
								gridRow2 = gridRow1 + colourGridWidth;
							}

							// process each column in the row
							uint32_t x = leftX;

							// get original 16 cells
							v128_t origCellsVec = wasm_v128_load(gridRow1 + leftX);

							// get initial neighbours
							if (x == 0) {
								n = 0;
								c = 0;
								s = 0;
							} else {
								n = *(gridRow0 + x - 1);
								c = *(gridRow1 + x - 1);
								s = *(gridRow2 + x - 1);
							}
							ne = *(gridRow0 + x);
							e = *(gridRow1 + x);
							se = *(gridRow2 + x);

							while (x < rightX - 1) {
								// shift neighbourhood left
								nw = n;
								n = ne;
								ne = *(gridRow0 + x + 1);
								w = c;
								c = e;
								e = *(gridRow1 + x + 1);
								sw = s;
								s = se;
								se = *(gridRow2 + x + 1);
								uint8_t state = c;

								uint32_t *lutc = lut0 + c * nCompressed;
								uint32_t *lutn = lut1 + n * nCompressed;
								uint32_t *lutne = lut2 + ne * nCompressed;
								uint32_t *lute = lut3 + e * nCompressed;
								uint32_t *lutse = lut4 + se * nCompressed;
								uint32_t *luts = lut5 + s * nCompressed;
								uint32_t *lutsw = lut6+ sw * nCompressed;
								uint32_t *lutw = lut7 + w * nCompressed;
								uint32_t *lutnw = lut8 + nw * nCompressed;

								for (uint32_t iRuleC = 0; iRuleC < nCompressed; iRuleC++) {
									uint32_t isMatch = lutc[iRuleC] & lutn[iRuleC];
									if (isMatch) {
										isMatch &= lutne[iRuleC] & lute[iRuleC];
										if (isMatch) {
											isMatch &= lutse[iRuleC] & luts[iRuleC];
											if (isMatch) {
												isMatch &= lutsw[iRuleC] & lutw[iRuleC] & lutnw[iRuleC];
												if (isMatch) {
													uint32_t iBit = 0;
													//uint32_t mask = 1;
													//while (!(isMatch & mask)) {
														//iBit++;
														//mask <<= 1;
													//}
													uint32_t v = isMatch;
													while ((v & 1) == 0) {
														iBit++;
														v >>= 1;
													}
													state = output[(iRuleC << 5) + iBit];
													break;
												}
											}
										}
									}
								}

								*(nextRow + x) = state;

								// next column
								x++;
							}

							// handle right edge
							nw = n;
							n = ne;
							w = c;
							c = e;
							sw = s;
							s = se;
							if (x == width - 1) {
								ne = 0;
								e = 0;
								se = 0;
							} else {
								ne = *(gridRow0 + x + 1);
								e = *(gridRow1 + x + 1);
								se = *(gridRow2 + x + 1);
							}

							// get the next state
							uint32_t *lutc = lut0 + c * nCompressed;
							uint32_t *lutn = lut1 + n * nCompressed;
							uint32_t *lutne = lut2 + ne * nCompressed;
							uint32_t *lute = lut3 + e * nCompressed;
							uint32_t *lutse = lut4 + se * nCompressed;
							uint32_t *luts = lut5 + s * nCompressed;
							uint32_t *lutsw = lut6+ sw * nCompressed;
							uint32_t *lutw = lut7 + w * nCompressed;
							uint32_t *lutnw = lut8 + nw * nCompressed;

							uint32_t state = c;

							for (uint32_t iRuleC = 0; iRuleC < nCompressed; iRuleC++) {
								uint32_t isMatch = lutc[iRuleC] & lutn[iRuleC];
								if (isMatch) {
									isMatch &= lutne[iRuleC] & lute[iRuleC];
									if (isMatch) {
										isMatch &= lutse[iRuleC] & luts[iRuleC];
										if (isMatch) {
											isMatch &= lutsw[iRuleC] & lutw[iRuleC] & lutnw[iRuleC];
											if (isMatch) {
												uint32_t iBit = 0;
												//uint32_t mask = 1;
												//while (!(isMatch & mask)) {
													//iBit++;
													//mask <<= 1;
												//}
												uint32_t v = isMatch;
												while ((v & 1) == 0) {
													iBit++;
													v >>= 1;
												}
												state = output[(iRuleC << 5) + iBit];
												break;
											}
										}
									}
								}
							}
							*(nextRow + x) = state;

							// load new row
							v128_t newCellsVec = wasm_v128_load(nextRow + leftX);

							// get original alive cells
							v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
							uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

							// get new alive cells
							v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
							uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// get new alive cells in correct order
							newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
							newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update population
							population += __builtin_popcount(newAlive);

							// check if any cell was alive in the source
							anyAlive |= origAlive;

							if (newAlive) {
								colOccupied |= newAlive;
								rowOccupied |= rowIndex;
							}

							// next row
							y++;
							rowIndex >>= 1;
							gridRow1 += colourGridWidth;
							nextRow += colourGridWidth;
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
					rightX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
				rightX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}

EMSCRIPTEN_KEEPALIVE
// compute RuleTable rule next generation for Moore neighbourhood (row and cell level skip)
void nextGenerationRuleTableMoore(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint32_t *const lut,
	const uint32_t lutSize,
	uint8_t *const output,
	const uint32_t nCompressed,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint16_t *const skipDirty,
	uint32_t *const skipState
) {
	// busy fallback: when most rows of the occupied tiles had to be computed in the last measured generation, the skip
	// bookkeeping costs more than it saves, so the plain kernel runs for skipState[6] generations; the skip state is then
	// rebuilt from scratch (skipState[0] no longer matches the counter) and the generation after the rebuild is measured again
	// skipState[6]: plain generations left, skipState[7]: current fallback length (doubles while the pattern stays busy)
	// an invalidation (skipState[0] = 0xffffffff) or a grid size change cancels a fallback in progress
	if (skipState[6] && skipState[0] != 0xffffffff && skipState[4] == width && skipState[5] == height) {
		skipState[6]--;
		nextGenerationRuleTableMoorePlain(colourGrid, nextColourGrid, colourGridWidth, tileGrid16, nextTileGrid16, colourTileHistoryGrid,
			tileGridWidth, tileGridSize, diedGrid, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, lut, lutSize, output, nCompressed,
			width, height, ySize, tileRows, tileCols, blankTileRow, blankTileRowWidth, blankColourRow, counter, bottomRightSet, bottomSet,
			topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, shared);
		return;
	}
	skipState[6] = 0;

	// the per neighbour LUTs
	const uint32_t nOffset = lutSize / 9;
	const uint32_t *const lut0 = lut, *const lut1 = lut + nOffset, *const lut2 = lut + nOffset * 2, *const lut3 = lut + nOffset * 3, *const lut4 = lut + nOffset * 4;
	const uint32_t *const lut5 = lut + nOffset * 5, *const lut6 = lut + nOffset * 6, *const lut7 = lut + nOffset * 7, *const lut8 = lut + nOffset * 8;

	// if the next state of a cell whose neighbourhood is entirely state 0 is 0, then any 16 cell row segment with no
	// non-zero cells in or around it can be skipped
	const uint32_t skipEmpty = (ruleTableCellMoore(lut0, lut1, lut2, lut3, lut4, lut5, lut6, lut7, lut8, output, nCompressed, 0, 0, 0, 0, 0, 0, 0, 0, 0) == 0);

	// change-driven tile skip
	// a cell's next state depends only on its Moore neighbourhood, so a tile whose cells and edge neighbours did not
	// change in the previous generation cannot change in this one; its cells are then already correct in the destination
	// buffer (which holds the previous generation) so nothing is written, and its bookkeeping is replayed from a cache
	// cell granularity: only the cells whose Moore neighbourhood changed are computed
	// skipDirty: 2 * tileRows * tileCols uint16, two dirty maps used alternately by counter parity; each entry is a
	// 16 bit mask of the tile's rows that may change (bit r = row r)
	// skipState: SKIP_HEADER words, then 3 words per tile (only the start is used: the last combined totals, see below), then
	// SKIP_GROUP_WORDS words per 16 tile group, then 8 words per tile (16 uint16 row alive masks), then 2 x 8 words per
	// tile (two maps by counter parity: per row a 16 bit mask of the cells that may change, bit i = column i; a dirty
	// row with an empty mask means the whole row), then 4 words per tile of tile contributions (see below)
	// header: [0] expected counter, [1] [2] [3] rule and kernel identity, [4] width, [5] height, [6] [7] busy fallback
	// to invalidate after any external change to the grid (edit, paste, reset, undo, wrap) set skipState[0] = 0xffffffff;
	// to mark cells instead, set the rows' bits in the map the next generation reads (skipDirty + (counter & 1) * tiles)
	// and clear or fill the rows' cell masks (0 or 0xffff = whole row)
	const uint32_t numTiles = tileRows * tileCols;
	// row granularity: each tile's dirty entry is a 16 bit mask of the rows that may change (bit r = row r of the tile)
	uint16_t *const dirtyCur = skipDirty + (counter & 1) * numTiles;
	uint16_t *const dirtyNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	// the 3 words per tile after the header hold the last combined totals, reused while no tile's occupancy changes:
	// [0] generations without an occupancy change (SKIP_STABLE = saved totals valid), [1] population, [2..5] bounding box,
	// then the tile grid they were made from, the next tile grid, and the column and row occupancy
	uint16_t *const lastTiles = (uint16_t *)(tileCache + 6), *const lastNext = lastTiles + tileGridSize;
	uint16_t *const lastCol = lastNext + tileGridSize, *const lastRow = lastCol + columnOccupiedWidth;
	uint32_t *const groupCache = tileCache + 3 * numTiles;
	// per tile, per row: the row's alive bits (in colOccupied order) when it was last computed
	uint16_t *const rowCache = (uint16_t *)(groupCache + tileGridSize * SKIP_GROUP_WORDS);
	// per tile, per row: a 16 bit mask of the cells (bit i = column i) that may change, in two maps used alternately;
	// a dirty row with an empty mask means the whole row (set from outside the iterator)
	uint16_t *const colMask = rowCache + numTiles * 16;
	uint16_t *const cmCur = colMask + (counter & 1) * numTiles * 16;
	uint16_t *const cmNext = colMask + ((counter & 1) ^ 1) * numTiles * 16;
	// per tile, what the tile contributed when it was last computed (an empty tile contributes nothing): population,
	// column and row occupancy, and its bits in the group's next tile set, the groups below and above, and spill flags
	// (4 words per tile after the cell masks: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words in all)
	uint32_t *const tPop = (uint32_t *)(colMask + 2 * numTiles * 16);
	uint16_t *const tCol = (uint16_t *)(tPop + numTiles), *const tRow = tCol + numTiles, *const tNext = tRow + numTiles;
	uint16_t *const tBelow = tNext + numTiles, *const tAbove = tBelow + numTiles;
	uint8_t *const tSpill = (uint8_t *)(tAbove + numTiles);

	// per row of tiles, which groups have a marked tile (bit tw = group tw), in two maps used alternately (after the tile
	// contributions: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words from the start, 4 words per tile row)
	uint64_t *const groupMarks = (uint64_t *)(tileCache + 31 * numTiles + SKIP_GROUP_WORDS * tileGridSize);
	uint64_t *const gmCur = groupMarks + (counter & 1) * tileRows;
	uint64_t *const gmNext = groupMarks + ((counter & 1) ^ 1) * tileRows;

	uint32_t fresh = 0, work8 = 0, occRows = 0;
	if (skipState[0] != counter || skipState[1] != (uint32_t)lut || skipState[2] != (uint32_t)output || skipState[3] != (nCompressed | (4u << 28)) || skipState[4] != width || skipState[5] != height) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		fresh = 1;
		memset(dirtyCur, 0xff, numTiles * sizeof(*dirtyCur));
		memset(gmCur, 0xff, tileRows * sizeof(*gmCur));
		memset(gmNext, 0, tileRows * sizeof(*gmNext));
		// tiles outside the tile set are empty, so a zeroed tile cache is right for every tile not computed in this
		// generation (a stale entry would be replayed if such a tile later joined the tile set without changing)
		memset(tileCache, 0, 3 * numTiles * sizeof(*tileCache));
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		memset(rowCache, 0, numTiles * 16 * sizeof(*rowCache));
		memset(dirtyNext, 0, numTiles * sizeof(*dirtyNext));
		memset(colMask, 0, 2 * numTiles * 16 * sizeof(*colMask));
		memset(tPop, 0, 4 * numTiles * sizeof(*tPop));
		skipState[1] = (uint32_t)lut;
		skipState[2] = (uint32_t)output;
		skipState[3] = (nCompressed | (4u << 28));
		skipState[4] = width;
		skipState[5] = height;
	}
	// (the current maps are cleared as they are consumed, so the next maps start empty)

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0, anyDied = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// the totals can be reused if the tile grid is the one they were made from and no tile's occupancy changes below
	// (once settled the tile grids cannot have changed so there is no need to check)
	const uint32_t settled = tileCache[0] == SKIP_SETTLED;
	const uint32_t sameTiles = settled || (tileCache[0] >= SKIP_STABLE && !memcmp(tileGrid, lastTiles, tileGridSize * sizeof(*tileGrid)));
	uint32_t occupancyChanged = 0;

	// if they cannot be reused then the totals are made in the first pass
	if (!sameTiles) {
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
	}

	// first pass: compute the cells that may change, and update the cached contributions of any tile whose occupancy changed
	uint32_t bottomY = 0;
	for (uint32_t th = 0; th < tileRows; th++) {
		uint16_t *const tileRow = tileGrid + th * tileGridWidth;
		const uint64_t marks = gmCur[th];
		gmCur[th] = 0;
		if (sameTiles) {
			// nothing to do for a row with no marked tile
			if (!marks) {
				bottomY += ySize;
				continue;
			}
		}
		uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *const diedRow = diedGrid + th * tileGridWidth;
		// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
		uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
		uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// (with an unchanged tile grid only the marked groups need looking at)
			if (sameTiles && !((marks >> tw) & 1)) continue;
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const uint16_t *const gd = dirtyCur + groupTile;
			const v128_t gdLo = wasm_v128_load(gd), gdHi = wasm_v128_load(gd + 8);
			const uint32_t gdirty = wasm_v128_any_true(wasm_v128_or(gdLo, gdHi));
			// (with an unchanged tile grid every group's cache is up to date unless one of its tiles is marked)
			if (!gdirty && sameTiles) continue;

			const uint32_t tiles = tileRow[tw];
			if (!(tiles | gdirty)) {
				// empty group
				diedRow[tw] = 0;
				continue;
			}

			// group cache: [0] valid, [1] tiles word, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
			const uint32_t cached = gc[0] && gc[1] == tiles;
			if (gdirty || (tiles && !cached)) {
				const uint32_t laneDirty = wasm_i16x8_bitmask(wasm_i16x8_ne(gdLo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(gdHi, zeroVec)) << 8);
				const uint32_t dirtyBits = __builtin_bitreverse32(laneDirty) >> 16;
				uint32_t diedTiles = 0, groupChanged = 0;
				occRows += 16 * __builtin_popcount(tiles);

				// compute each tile of the set that may change (tile bit b is lane 15 - b)
				for (uint32_t work = tiles & dirtyBits; work; work &= work - 1) {
					const int32_t bit = __builtin_ctz(work);
					const uint32_t tx = (tw << 4) + (15 - bit), leftX = tx * xSize;
					const uint32_t ti = groupTile + (15 - bit);
					const uint32_t dmask = dirtyCur[ti];
					uint16_t *const rc = rowCache + 16 * ti;
					uint16_t *const cmTile = cmCur + 16 * ti;
					uint32_t anyAlive = 0, tileChanged = 0;
	
					// compute only the dirty rows
					for (uint32_t dm2 = dmask; dm2; dm2 &= dm2 - 1) {
						const uint32_t r = __builtin_ctz(dm2);
						const uint32_t y = bottomY + r;
						const uint8_t *const r1 = grid + y * colourGridWidth + leftX;
						const uint8_t *const r0 = (y > 0) ? r1 - colourGridWidth : blankColourRow + leftX;
						const uint8_t *const r2 = (y < height - 1) ? r1 + colourGridWidth : blankColourRow + leftX;
						uint8_t *const nr = nextGrid + y * colourGridWidth + leftX;
						uint32_t cm = cmTile[r], rowChg = 0, wholeRow = 1;

						if (cm && __builtin_popcount(cm) <= 6) {
							// only the cells whose neighbourhood changed; the others already hold their value
							uint32_t flips = 0;
							work8 += 4;
							do {
								const uint32_t i = __builtin_ctz(cm);
								cm &= cm - 1;
								const uint32_t hasWest = leftX + i, hasEast = leftX + i + 1 < width;
								const int32_t iw = (int32_t)i - 1;
								const uint32_t nw = hasWest ? r0[iw] : 0, n = r0[i], ne = hasEast ? r0[i + 1] : 0;
								const uint32_t w = hasWest ? r1[iw] : 0, c = r1[i], e = hasEast ? r1[i + 1] : 0;
								const uint32_t sw = hasWest ? r2[iw] : 0, s = r2[i], se = hasEast ? r2[i + 1] : 0;
								const uint32_t v = ruleTableCellMoore(lut0, lut1, lut2, lut3, lut4, lut5, lut6, lut7, lut8, output, nCompressed, c, n, ne, e, se, s, sw, w, nw);
								nr[i] = (uint8_t)v;
								rowChg |= (uint32_t)(v != c) << i;
								flips |= (uint32_t)(!v != !c);
							} while (cm);
							// the row's occupancy, births and deaths only need work if a cell went to or from state 0
							wholeRow = flips;
						} else {
							const v128_t origCellsVec = wasm_v128_load(r1);
							work8 += 10;
							const uint32_t hasEast = leftX + 16 < width;
							const uint32_t westAbove = leftX ? r0[-1] : 0, westCell = leftX ? r1[-1] : 0, westBelow = leftX ? r2[-1] : 0;
							const uint32_t eastAbove = hasEast ? r0[16] : 0, eastCell = hasEast ? r1[16] : 0, eastBelow = hasEast ? r2[16] : 0;
							if (skipEmpty && !((westCell | eastCell | westAbove | eastAbove | westBelow | eastBelow) || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(wasm_v128_load(r0), origCellsVec), wasm_v128_load(r2))))) {
								// every cell's neighbourhood is all zero so every next state is zero
								wasm_v128_store(nr, zeroVec);
							} else {
								// 16 independent cell computations, fully unrolled so they overlap
								uint32_t nw = westAbove, n = r0[0], w = westCell, c = r1[0], sw = westBelow, s = r2[0];
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) {
									const uint32_t ne = (i < 15) ? r0[i + 1] : eastAbove, e = (i < 15) ? r1[i + 1] : eastCell, se = (i < 15) ? r2[i + 1] : eastBelow;
									nr[i] = ruleTableCellMoore(lut0, lut1, lut2, lut3, lut4, lut5, lut6, lut7, lut8, output, nCompressed, c, n, ne, e, se, s, sw, w, nw);
									nw = n; n = ne; w = c; c = e; sw = s; s = se;
								}
							}
							rowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), origCellsVec));
						}

						// note any change in this row of the tile
						if (rowChg) {
							// Moore: a changed cell affects the 3 x 3 block around it, so the changed columns widened by one
							// are marked in this row and the rows above and below, spilling into the neighbouring tiles
							const uint16_t spread = (uint16_t)(rowChg | (rowChg << 1) | (rowChg >> 1));
							const uint32_t west = (rowChg & 1) && tx > 0, east = (rowChg & 0x8000) && tx < tileCols - 1;
							if (r > 0 && r < 15) {
								// the three rows are in this tile
								const uint16_t rows = (uint16_t)(7u << (r - 1));
								uint16_t *const cn = cmNext + 16 * ti + r;
								dirtyNext[ti] |= rows; gmNext[th] |= 1ull << tw;
								cn[-1] |= spread; cn[0] |= spread; cn[1] |= spread;
								if (west) { dirtyNext[ti - 1] |= rows; gmNext[th] |= 1ull << ((tx - 1) >> 4); cn[-17] |= 0x8000; cn[-16] |= 0x8000; cn[-15] |= 0x8000; }
								if (east) { dirtyNext[ti + 1] |= rows; gmNext[th] |= 1ull << ((tx + 1) >> 4); cn[15] |= 1; cn[16] |= 1; cn[17] |= 1; }
							} else {
								for (int32_t dr = -1; dr <= 1; dr++) {
									int32_t rr = (int32_t)r + dr;
									uint32_t t2 = ti, th2 = th;
									if (rr < 0) { if (th == 0) continue; rr = 15; t2 = ti - tileCols; th2 = th - 1; }
									else if (rr > 15) { if (th == tileRows - 1) continue; rr = 0; t2 = ti + tileCols; th2 = th + 1; }
									dirtyNext[t2] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << tw; cmNext[16 * t2 + rr] |= spread;
									if (west) { dirtyNext[t2 - 1] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << ((tx - 1) >> 4); cmNext[16 * (t2 - 1) + rr] |= 0x8000; }
									if (east) { dirtyNext[t2 + 1] |= (uint16_t)(1 << rr); gmNext[th2] |= 1ull << ((tx + 1) >> 4); cmNext[16 * (t2 + 1) + rr] |= 1; }
								}
							}
						}

						if (wholeRow) {
							// get original and new alive cells
							const uint32_t origAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(r1), zeroVec));
							const uint32_t newAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), zeroVec));
							// cached in column occupied order
							const uint32_t newOcc = __builtin_bitreverse32(newAlive) >> 16;

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// does the tile's occupancy change?
							tileChanged |= (origAlive ^ newAlive) | (newOcc ^ rc[r]);
							rc[r] = (uint16_t)newOcc;

							// check if any cell was alive in the source (rows without a change of occupancy cannot decide this)
							anyAlive |= origAlive;
						}
					}

					// consumed: clear this tile's marks in the current maps
					dirtyCur[ti] = 0;
					wasm_v128_store(cmTile, zeroVec);
					wasm_v128_store(cmTile + 8, zeroVec);

					if (tileChanged) {
						uint32_t nextTiles = 0, belowNextTiles = 0, aboveNextTiles = 0, gSpill = 0;
						uint32_t colOccupied = 0, rowOccupied = 0, neighbours = 0, tilePop = 0;
						groupChanged = 1;
						// the tile's bookkeeping from its 16 cached rows
						{
							const v128_t lo = wasm_v128_load(rc), hi = wasm_v128_load(rc + 8);
							const v128_t pc = wasm_i8x16_add(wasm_i8x16_popcnt(lo), wasm_i8x16_popcnt(hi));
							const v128_t p32 = wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(pc));
							tilePop = wasm_u32x4_extract_lane(p32, 0) + wasm_u32x4_extract_lane(p32, 1) + wasm_u32x4_extract_lane(p32, 2) + wasm_u32x4_extract_lane(p32, 3);
							const v128_t o = wasm_v128_or(lo, hi);
							uint64_t o64 = wasm_u64x2_extract_lane(o, 0) | wasm_u64x2_extract_lane(o, 1);
							o64 |= o64 >> 32; o64 |= o64 >> 16;
							colOccupied = (uint32_t)o64 & 0xffff;
							const uint32_t occ = wasm_i16x8_bitmask(wasm_i16x8_ne(lo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(hi, zeroVec)) << 8);
							rowOccupied = __builtin_bitreverse32(occ) >> 16;
						}

						tPop[ti] = tilePop;
						// the tile's column and row occupied cells
						tCol[ti] = (uint16_t)colOccupied;
						tRow[ti] = (uint16_t)rowOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// the tile's contribution to the group's next tile sets
						tNext[ti] = (uint16_t)nextTiles;
						tBelow[ti] = (uint16_t)belowNextTiles;
						tAbove[ti] = (uint16_t)aboveNextTiles;
						tSpill[ti] = (uint8_t)gSpill;
					}
				}

				// drop marks on tiles of the group outside the tile set (they are not computed)
				for (uint32_t out = dirtyBits & ~tiles; out; out &= out - 1) {
					const uint32_t t2 = groupTile + (15 - __builtin_ctz(out));
					dirtyCur[t2] = 0; wasm_v128_store(cmCur + 16 * t2, zeroVec); wasm_v128_store(cmCur + 16 * t2 + 8, zeroVec);
				}

				if (groupChanged || (tiles && !cached)) {
					occupancyChanged = 1;
					// combine the contributions of the tiles in the set (lane k is tile bit 15 - k)
					const v128_t tilesVec = wasm_i16x8_splat((int16_t)tiles);
					const v128_t laneLo = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(32768, 16384, 8192, 4096, 2048, 1024, 512, 256)), zeroVec);
					const v128_t laneHi = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(128, 64, 32, 16, 8, 4, 2, 1)), zeroVec);
					#define LV_OR16(arr) ({ const v128_t o_ = wasm_v128_or(wasm_v128_and(wasm_v128_load((arr) + groupTile), laneLo), wasm_v128_and(wasm_v128_load((arr) + groupTile + 8), laneHi)); \
						const v128_t o2_ = wasm_v128_or(o_, wasm_i32x4_shuffle(o_, o_, 2, 3, 0, 1)); const v128_t o3_ = wasm_v128_or(o2_, wasm_i32x4_shuffle(o2_, o2_, 1, 0, 3, 2)); \
						(uint32_t)(wasm_u16x8_extract_lane(o3_, 0) | wasm_u16x8_extract_lane(o3_, 1)); })
					const uint32_t nextTiles = LV_OR16(tNext), belowNextTiles = LV_OR16(tBelow), aboveNextTiles = LV_OR16(tAbove), gRow = LV_OR16(tRow);
					#undef LV_OR16
					const v128_t gColLo = wasm_v128_and(wasm_v128_load(tCol + groupTile), laneLo), gColHi = wasm_v128_and(wasm_v128_load(tCol + groupTile + 8), laneHi);
					uint32_t gPop, gSpill;
					{
						const v128_t m0 = wasm_i32x4_extend_low_i16x8(laneLo), m1 = wasm_i32x4_extend_high_i16x8(laneLo), m2 = wasm_i32x4_extend_low_i16x8(laneHi), m3 = wasm_i32x4_extend_high_i16x8(laneHi);
						v128_t p = wasm_i32x4_add(wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile), m0), wasm_v128_and(wasm_v128_load(tPop + groupTile + 4), m1)),
							wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile + 8), m2), wasm_v128_and(wasm_v128_load(tPop + groupTile + 12), m3)));
						p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 2, 3, 0, 1)); p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 1, 0, 3, 2));
						gPop = wasm_u32x4_extract_lane(p, 0);
						v128_t sp = wasm_v128_and(wasm_v128_load(tSpill + groupTile), wasm_i8x16_narrow_i16x8(laneLo, laneHi));
						sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 2, 3, 0, 1)); sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 1, 0, 3, 2));
						const uint32_t s4 = wasm_u32x4_extract_lane(sp, 0);
						gSpill = (s4 | (s4 >> 8) | (s4 >> 16) | (s4 >> 24)) & 0xff;
					}

					gc[0] = 1; gc[1] = tiles; gc[2] = gPop; gc[3] = gRow; gc[4] = nextTiles; gc[5] = belowNextTiles;
					gc[6] = aboveNextTiles; gc[7] = gSpill; gc[8] = diedTiles;
					wasm_v128_store(gc + 9, gColLo); wasm_v128_store(gc + 13, gColHi);
				}
			}

			// add the group to the totals
			if (!sameTiles) {
				if (tiles) anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
				else diedRow[tw] = 0;
			}
		}

		// next tile rows
		bottomY += ySize;
	}

	if (!sameTiles) {
		// the totals were made in the first pass
	} else if (!occupancyChanged) {
		// every tile contributes what it did last time: so do the totals (and no tile died)
		if (!settled) {
			memcpy(nextTileGrid, lastNext, tileGridSize * sizeof(*nextTileGrid));
			memset(diedGrid, 0, tileGridSize * sizeof(*diedGrid));
		}
		memcpy(columnOccupied16, lastCol, columnOccupiedWidth * sizeof(*columnOccupied16));
		memcpy(rowOccupied16, lastRow, rowOccupiedWidth * sizeof(*rowOccupied16));
		population = tileCache[1];
	} else {
		// second pass: combine the cached contributions of every group
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *const tileRow = tileGrid + th * tileGridWidth;
			uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
			uint16_t *const diedRow = diedGrid + th * tileGridWidth;
			// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
			uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
			uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
				if (!tileRow[tw]) { diedRow[tw] = 0; continue; }
				anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
			}
		}
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died (if any did)
	if (anyDied) {
		clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);
	}

	// set the history tile grid to the colour tile grid (once settled it already includes both)
	if (!settled || occupancyChanged) {
		uint32_t y = 0;
		for (; y + 8 <= tileGridSize; y += 8) {
			wasm_v128_store(colourTileHistoryGrid + y, wasm_v128_or(wasm_v128_load(colourTileHistoryGrid + y), wasm_v128_or(wasm_v128_load(tileGrid + y), wasm_v128_load(nextTileGrid + y))));
		}
		for (; y < tileGridSize; y++) colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// decide whether to fall back to the plain kernel (never on a rebuild generation, where every row is computed):
	// work8 is the measured cost of the rows computed, in eighths of a plain kernel row (4 for a row with a few cells to
	// compute, 10 for a whole row), so fall back when it is more than the plain kernel's cost, which is every occupied row
	if (!fresh) {
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			// only the groups that were not skipped have been counted so far: count them all
			occRows = 0;
			for (uint32_t i = 0; i < tileGridSize; i++) occRows += 16 * __builtin_popcount(tileGrid[i]);
		}
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			skipState[7] = skipState[7] ? (skipState[7] < SKIP_BUSY_MAX ? skipState[7] * 2 : SKIP_BUSY_MAX) : SKIP_BUSY_START;
			skipState[6] = skipState[7];
		} else {
			skipState[7] = 0;
		}
	}

	// return data to JS
	skipState[0] = counter + 1;

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	if (sameTiles && !occupancyChanged) {
		for (uint32_t i = 0; i < 4; i++) shared[i] = tileCache[2 + i];
		if (tileCache[0] < SKIP_SETTLED) tileCache[0]++;
	} else {
		(void) updateBoundingBoxSIMD(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
		// save the totals once occupancy has been stable for a few generations: while it keeps changing they would not be
		// reused, and saving them would cost more than it gains
		tileCache[0] = occupancyChanged ? 0 : (tileCache[0] < SKIP_STABLE ? tileCache[0] + 1 : SKIP_STABLE);
		if (tileCache[0] == SKIP_STABLE) {
			tileCache[1] = population;
			for (uint32_t i = 0; i < 4; i++) tileCache[2 + i] = shared[i];
			memcpy(lastTiles, tileGrid, tileGridSize * sizeof(*lastTiles));
			memcpy(lastNext, nextTileGrid, tileGridSize * sizeof(*lastNext));
			memcpy(lastCol, columnOccupied16, columnOccupiedWidth * sizeof(*lastCol));
			memcpy(lastRow, rowOccupied16, rowOccupiedWidth * sizeof(*lastRow));
		}
	}
}


// compute the next state of one cell for a RuleTable rule with hexagonal neighbourhood
static inline uint32_t ruleTableCellHex(
	const uint32_t *const lut0, const uint32_t *const lut1, const uint32_t *const lut2, const uint32_t *const lut3, const uint32_t *const lut4,
	const uint32_t *const lut5, const uint32_t *const lut6,
	const uint8_t *const output, const uint32_t nCompressed,
	const uint32_t c, const uint32_t n, const uint32_t e, const uint32_t se, const uint32_t s, const uint32_t w, const uint32_t nw
) {
	const uint32_t *const lutc = lut0 + c * nCompressed;
	const uint32_t *const lutn = lut1 + n * nCompressed;
	const uint32_t *const lute = lut2 + e * nCompressed;
	const uint32_t *const lutse = lut3 + se * nCompressed;
	const uint32_t *const luts = lut4 + s * nCompressed;
	const uint32_t *const lutw = lut5 + w * nCompressed;
	const uint32_t *const lutnw = lut6 + nw * nCompressed;

	for (uint32_t iRuleC = 0; iRuleC < nCompressed; iRuleC++) {
		uint32_t isMatch = lutc[iRuleC] & lutn[iRuleC];
		if (isMatch) {
			isMatch &= lute[iRuleC] & lutse[iRuleC];
			if (isMatch) {
				isMatch &= luts[iRuleC] & lutw[iRuleC] & lutnw[iRuleC];
				if (isMatch) {
					return output[(iRuleC << 5) + __builtin_ctz(isMatch)];
				}
			}
		}
	}

	return c;
}

EMSCRIPTEN_KEEPALIVE
// compute RuleTable rule next generation for hexagonal neighbourhood
void nextGenerationRuleTableHex(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint32_t *const lut,
	const uint32_t lutSize,
	uint8_t *const output,
	const uint32_t nCompressed,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint8_t *const skipDirty,
	uint32_t *const skipState
) {
	// compute the offsets in the LUT array
	const uint32_t nOffset = lutSize / 7;

	// get the pointers to the per neighbour LUTs
	const uint32_t *const lut0 = lut + nOffset * 0;
	const uint32_t *const lut1 = lut + nOffset * 1;
	const uint32_t *const lut2 = lut + nOffset * 2;
	const uint32_t *const lut3 = lut + nOffset * 3;
	const uint32_t *const lut4 = lut + nOffset * 4;
	const uint32_t *const lut5 = lut + nOffset * 5;
	const uint32_t *const lut6 = lut + nOffset * 6;

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// next state of a cell whose hexagonal neighbourhood is entirely state 0
	// if this is 0 then any 16 cell row segment with no non-zero cells in or around it can be skipped
	const uint32_t zeroState = ruleTableCellHex(lut0, lut1, lut2, lut3, lut4, lut5, lut6, output, nCompressed, 0, 0, 0, 0, 0, 0, 0);
	const uint32_t skipEmpty = (zeroState == 0);

	// change-driven tile skip
	// a cell's next state depends only on its hexagonal neighbourhood, so a tile that was processed (or skipped) in the
	// previous generation, and in which neither its own cells nor any neighbouring cell inside its neighbourhood changed,
	// cannot change in this generation; the destination buffer then already holds its cells (they are the same as the source)
	// so nothing is written and its bookkeeping is replayed from a cache
	// skipDirty: 2 * tileRows * tileCols bytes, two maps used alternately by counter parity; each byte has SKIP_PROCESSED set
	// if the tile was processed or skipped in the generation that wrote the map and SKIP_DIRTY set if it or a neighbour changed
	// skipState: SKIP_HEADER words, then SKIP_TILE_WORDS per tile, then SKIP_GROUP_WORDS per 16 tile group
	// header: [0] expected counter, [1] [2] [3] rule identity, [4] width, [5] height, [6] kernel, [7] rule identity
	// any change to the grid made outside the iterator must set skipState[0] = 0xffffffff (or mark the affected tiles dirty)
	const uint32_t numTiles = tileRows * tileCols;
	const uint8_t *const skipCur = skipDirty + (counter & 1) * numTiles;
	uint8_t *const skipNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	uint32_t *const groupCache = tileCache + SKIP_TILE_WORDS * numTiles;

	if (skipState[0] != counter || skipState[1] != (uint32_t)lut || skipState[2] != (uint32_t)output || skipState[3] != nCompressed
		|| skipState[4] != width || skipState[5] != height || skipState[6] != 5 || skipState[7] != lutSize) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		memset((uint8_t *)skipCur, SKIP_DIRTY, numTiles);
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		skipState[1] = (uint32_t)lut;
		skipState[2] = (uint32_t)output;
		skipState[3] = nCompressed;
		skipState[4] = width;
		skipState[5] = height;
		skipState[6] = 5;
		skipState[7] = lutSize;
	}
	memset(skipNext, 0, numTiles);

	// lane i of a 16 tile group is tile bit 15 - i
	const v128_t laneByteVec = wasm_u8x16_make(1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0);
	const v128_t laneBitVec = wasm_u8x16_make(128, 64, 32, 16, 8, 4, 2, 1, 128, 64, 32, 16, 8, 4, 2, 1);
	const v128_t processedVec = wasm_u8x16_splat(SKIP_PROCESSED);


	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// the group's tiles that were processed or skipped last generation with no change in or around them
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const v128_t tileLaneVec = wasm_v128_any_true(wasm_v128_and(wasm_i8x16_swizzle(wasm_i16x8_splat(tiles), laneByteVec), laneBitVec)) ?
				wasm_i8x16_ne(wasm_v128_and(wasm_i8x16_swizzle(wasm_i16x8_splat(tiles), laneByteVec), laneBitVec), zeroVec) : zeroVec;
			const uint32_t groupClean = wasm_i8x16_all_true(wasm_v128_or(wasm_i8x16_eq(wasm_v128_load(skipCur + groupTile), processedVec), wasm_v128_not(tileLaneVec)));

			// group cache: [0] valid, [1] tiles, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const groupEntry = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;

			// check if any are occupied
			if (tiles && groupClean && groupEntry[0] && groupEntry[1] == tiles) {
				// no tile in the group can change: replay the group's cached effects
				population += groupEntry[2];
				rowOccupied16[th] |= groupEntry[3];
				for (uint32_t k = 0; k < 8; k++) {
					columnOccupied16[(tw << 4) + 2 * k] |= groupEntry[9 + k] & 0xffff;
					columnOccupied16[(tw << 4) + 2 * k + 1] |= groupEntry[9 + k] >> 16;
				}
				nextTileRow[tw] |= groupEntry[4];
				if (th > 0) {
					belowNextTileRow[tw] |= groupEntry[5];
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= groupEntry[6];
				}
				const uint32_t spill = groupEntry[7];
				if (spill) {
					if (spill & 1) nextTileRow[tw - 1] |= 1;
					if (spill & 2) nextTileRow[tw + 1] |= (1 << 15);
					if (spill & 4) belowNextTileRow[tw - 1] |= 1;
					if (spill & 8) belowNextTileRow[tw + 1] |= (1 << 15);
					if (spill & 16) aboveNextTileRow[tw - 1] |= 1;
					if (spill & 32) aboveNextTileRow[tw + 1] |= (1 << 15);
				}
				diedTiles = groupEntry[8];

				// the group's tiles were skipped this generation
				wasm_v128_store(skipNext + groupTile, wasm_v128_or(wasm_v128_load(skipNext + groupTile), wasm_v128_and(tileLaneVec, processedVec)));

				// next tile columns
				leftX += xSize << 4;
			} else if (tiles) {
				// the group's effects are collected locally, applied at the end and cached
				uint32_t nextTiles = 0;
				uint32_t belowNextTiles = 0;
				uint32_t aboveNextTiles = 0;
				uint32_t groupRow = 0;
				uint32_t groupSpill = 0;
				uint16_t groupCol[16] = {0};
				const uint32_t groupPopBefore = population;

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// tile cache: [0] population, [1] colOccupied | rowOccupied << 16, [2] anyAlive
						const uint32_t skipX = (tw << 4) + (15 - bit);
						const uint32_t skipTile = th * tileCols + skipX;
						uint32_t *const tileEntry = tileCache + SKIP_TILE_WORDS * skipTile;

						if (skipCur[skipTile] == SKIP_PROCESSED) {
							// neither this tile nor its neighbours changed last generation so the tile cannot change, and the
							// destination already holds its cells: replay the cached bookkeeping (there are no births or deaths)
							population += tileEntry[0];
							colOccupied = tileEntry[1] & 0xffff;
							rowOccupied = tileEntry[1] >> 16;
							anyAlive = tileEntry[2];
							skipNext[skipTile] |= SKIP_PROCESSED;
						} else {
							// lanes in which any cell of this tile changed
							v128_t changedVec = zeroVec;
							const uint32_t popBefore = population;

							// process the bottom row of the tile
							uint32_t rowIndex = 32768;

							// whether the cell to the right of the tile is inside the grid
							const uint32_t hasEast = (leftX + 16 < width);

							const uint32_t hasWest = (leftX > 0);

							// process each row of the tile
							const uint8_t *gridRow1 = grid + bottomY * colourGridWidth + leftX;
							uint8_t *nextRow = nextGrid + bottomY * colourGridWidth + leftX;

							// blank row aligned with this tile so the corner cells can be read at the grid edges
							const uint8_t *blankRow = blankColourRow + leftX;

							for (uint32_t y = bottomY; y < topY; y++) {
								// get the rows above and below handling the grid edges
								const uint8_t *gridRow0 = (y > 0) ? gridRow1 - colourGridWidth : blankRow;
								const uint8_t *gridRow2 = (y < height - 1) ? gridRow1 + colourGridWidth : blankRow;

								// get the 16 cells in this row and the rows above and below
								const v128_t origCellsVec = wasm_v128_load(gridRow1);
								const v128_t aboveCellsVec = wasm_v128_load(gridRow0);
								const v128_t belowCellsVec = wasm_v128_load(gridRow2);

								// get the cells either side of the three rows
								const uint32_t westCell = hasWest ? gridRow1[-1] : 0;
								const uint32_t eastCell = hasEast ? gridRow1[16] : 0;
								const uint32_t aboveWestCell = hasWest ? gridRow0[-1] : 0;
								const uint32_t aboveEastCell = hasEast ? gridRow0[16] : 0;
								const uint32_t belowWestCell = hasWest ? gridRow2[-1] : 0;
								const uint32_t belowEastCell = hasEast ? gridRow2[16] : 0;
								const uint32_t edgeCells = westCell | eastCell | aboveWestCell | aboveEastCell | belowWestCell | belowEastCell;

								if (skipEmpty && !(edgeCells || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(aboveCellsVec, origCellsVec), belowCellsVec)))) {
									// every cell's neighbourhood is all zero so every next state is zero
									// there are no births, deaths or population and no occupancy to record
									wasm_v128_store(nextRow, zeroVec);
								} else {
									v128_t newCellsVec;

									// compute the next state for each of the 16 cells
									// (ne is only used to shift into n since the hexagonal neighbourhood has no ne or sw)
									uint32_t nw = aboveWestCell, n = gridRow0[0];
									uint32_t w = westCell, c = gridRow1[0];
									uint32_t s = gridRow2[0];

									for (uint32_t i = 0; i < 16; i++) {
										const uint32_t ne = (i < 15) ? gridRow0[i + 1] : aboveEastCell;
										const uint32_t e = (i < 15) ? gridRow1[i + 1] : eastCell;
										const uint32_t se = (i < 15) ? gridRow2[i + 1] : belowEastCell;
										nextRow[i] = ruleTableCellHex(lut0, lut1, lut2, lut3, lut4, lut5, lut6, output, nCompressed, c, n, e, se, s, w, nw);

										// shift neighbourhood left
										nw = n;
										n = ne;
										w = c;
										c = e;
										s = se;
									}

									// load new row
									newCellsVec = wasm_v128_load(nextRow);

									// note which cells in this row changed
									changedVec = wasm_v128_or(changedVec, wasm_i8x16_ne(newCellsVec, origCellsVec));

									// get original alive cells
									v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
									uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

									// get new alive cells
									v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
									uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

									// update births and deaths
									births += __builtin_popcount(newAlive & ~origAlive);
									deaths += __builtin_popcount(origAlive & ~newAlive);

									// get new alive cells in correct order
									newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
									newAlive = wasm_i8x16_bitmask(newAliveVec);

									// update population
									population += __builtin_popcount(newAlive);

									// check if any cell was alive in the source
									anyAlive |= origAlive;

									if (newAlive) {
										colOccupied |= newAlive;
										rowOccupied |= rowIndex;
									}
								}

								// next row
								rowIndex >>= 1;
								gridRow1 += colourGridWidth;
								nextRow += colourGridWidth;
							}

							// save the bookkeeping for when the tile is skipped
							tileEntry[0] = population - popBefore;
							tileEntry[1] = colOccupied | (rowOccupied << 16);
							tileEntry[2] = anyAlive;

							const uint32_t changed = wasm_i8x16_bitmask(changedVec);
							if (changed) {
								// which cells in the first and last rows changed
								const uint32_t tileOffset = bottomY * colourGridWidth + leftX;
								const uint32_t lastOffset = tileOffset + (ySize - 1) * colourGridWidth;
								const uint32_t firstRowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nextGrid + tileOffset), wasm_v128_load(grid + tileOffset)));
								const uint32_t lastRowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nextGrid + lastOffset), wasm_v128_load(grid + lastOffset)));

								// mark this tile, and each neighbouring tile whose neighbourhood includes a changed cell, to be processed
								// next generation
								skipNext[skipTile] |= SKIP_PROCESSED | SKIP_DIRTY;
								const uint32_t hasLeft = (skipX > 0), hasRight = (skipX < tileCols - 1);
								const uint32_t hasBelow = (th > 0), hasAbove = (th < tileRows - 1);
								if ((changed & 1) && hasLeft) skipNext[skipTile - 1] |= SKIP_DIRTY;
								if ((changed & 0x8000) && hasRight) skipNext[skipTile + 1] |= SKIP_DIRTY;
								if (firstRowChg && hasBelow) skipNext[skipTile - tileCols] |= SKIP_DIRTY;
								if (lastRowChg && hasAbove) skipNext[skipTile + tileCols] |= SKIP_DIRTY;
								// hexagonal: a cell's neighbourhood includes the cells at (x - 1, y - 1) and (x + 1, y + 1) but not the other
								// two diagonals, so the bottom left corner affects the tile below left and the top right corner the tile above right
								if ((firstRowChg & 1) && hasBelow && hasLeft) skipNext[skipTile - tileCols - 1] |= SKIP_DIRTY;
								if ((lastRowChg & 0x8000) && hasAbove && hasRight) skipNext[skipTile + tileCols + 1] |= SKIP_DIRTY;
							} else {
								skipNext[skipTile] |= SKIP_PROCESSED;
							}
						}

						// update the column and row occupied cells
						groupCol[15 - bit] = colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						groupRow |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}

				// apply the occupancy and the tiles set in the neighbouring groups
				rowOccupied16[th] |= groupRow;
				for (uint32_t k = 0; k < 16; k++) {
					columnOccupied16[(tw << 4) + k] |= groupCol[k];
				}
				if (groupSpill) {
					if (groupSpill & 1) nextTileRow[tw - 1] |= 1;
					if (groupSpill & 2) nextTileRow[tw + 1] |= (1 << 15);
					if (groupSpill & 4) belowNextTileRow[tw - 1] |= 1;
					if (groupSpill & 8) belowNextTileRow[tw + 1] |= (1 << 15);
					if (groupSpill & 16) aboveNextTileRow[tw - 1] |= 1;
					if (groupSpill & 32) aboveNextTileRow[tw + 1] |= (1 << 15);
				}

				// cache the group's effects for when every tile in it is skipped
				groupEntry[0] = 1;
				groupEntry[1] = tiles;
				groupEntry[2] = population - groupPopBefore;
				groupEntry[3] = groupRow;
				groupEntry[4] = nextTiles;
				groupEntry[5] = belowNextTiles;
				groupEntry[6] = aboveNextTiles;
				groupEntry[7] = groupSpill;
				groupEntry[8] = diedTiles;
				for (uint32_t k = 0; k < 8; k++) {
					groupEntry[9 + k] = groupCol[2 * k] | ((uint32_t)groupCol[2 * k + 1] << 16);
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// the next call continues from this generation
	skipState[0] = counter + 1;

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}


// compute the next state of one cell for a RuleTable rule with von Neumann neighbourhood
static inline uint32_t ruleTableCellVN(
	const uint32_t *const lut0, const uint32_t *const lut1, const uint32_t *const lut2, const uint32_t *const lut3, const uint32_t *const lut4,
	const uint8_t *const output, const uint32_t nCompressed,
	const uint32_t c, const uint32_t n, const uint32_t e, const uint32_t s, const uint32_t w
) {
	const uint32_t *const lutc = lut0 + c * nCompressed;
	const uint32_t *const lutn = lut1 + n * nCompressed;
	const uint32_t *const lute = lut2 + e * nCompressed;
	const uint32_t *const luts = lut3 + s * nCompressed;
	const uint32_t *const lutw = lut4 + w * nCompressed;

	for (uint32_t iRuleC = 0; iRuleC < nCompressed; iRuleC++) {
		uint32_t isMatch = lutc[iRuleC] & lutn[iRuleC];
		if (isMatch) {
			isMatch &= lute[iRuleC] & luts[iRuleC] & lutw[iRuleC];
			if (isMatch) {
				return output[(iRuleC << 5) + __builtin_ctz(isMatch)];
			}
		}
	}

	return c;
}

// plain RuleTableVN kernel (no skip), used by the row skip kernel for busy generations
static void nextGenerationRuleTableVNPlain(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint32_t *const lut,
	const uint32_t lutSize,
	uint8_t *const output,
	const uint32_t nCompressed,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared
) {
	uint32_t n, e, s, w, c;

	// compute the offsets in the LUT array
	uint32_t nOffset = lutSize / 5;

	// get the pointers to the per neighbour LUTs
	uint32_t *const lut0 = lut;
	uint32_t *const lut1 = lut + nOffset;
	uint32_t *const lut2 = lut + nOffset * 2;
	uint32_t *const lut3 = lut + nOffset * 3;
	uint32_t *const lut4 = lut + nOffset * 4;

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;
		uint32_t rightX = leftX + xSize;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// check if any are occupied
			if (tiles) {
				// get the destination
				uint32_t nextTiles = *(nextTileRow + tw);
				uint32_t belowNextTiles = *(belowNextTileRow + tw);
				uint32_t aboveNextTiles = *(aboveNextTileRow + tw);

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// process the bottom row of the tile
						uint32_t y = bottomY;
						uint32_t rowIndex = 32768;

						// process each row of the tile
						uint8_t *gridRow1 = grid + bottomY * colourGridWidth;
						uint8_t *nextRow = nextGrid + bottomY * colourGridWidth;

						while (y < topY) {
							uint8_t *gridRow0 = blankColourRow;
							uint8_t *gridRow2 = blankColourRow;

							// deal with bottom row of the grid
							if (y > 0) {
								gridRow0 = gridRow1 - colourGridWidth;
							}
							// deal with top row of the grid
							if (y < height - 1) {
								gridRow2 = gridRow1 + colourGridWidth;
							}

							// process each column in the row
							uint32_t x = leftX;

							// get original 16 cells
							v128_t origCellsVec = wasm_v128_load(gridRow1 + leftX);

							// get initial neighbours
							if (x == 0) {
								c = 0;
							} else {
								c = *(gridRow1 + x - 1);
							}
							e = *(gridRow1 + x);

							while (x < rightX - 1) {
								// shift neighbourhood left
								n = *(gridRow0 + x);
								w = c;
								c = e;
								e = *(gridRow1 + x + 1);
								s = *(gridRow2 + x);
								uint8_t state = c;

								uint32_t *lutc = lut0 + c * nCompressed;
								uint32_t *lutn = lut1 + n * nCompressed;
								uint32_t *lute = lut2 + e * nCompressed;
								uint32_t *luts = lut3 + s * nCompressed;
								uint32_t *lutw = lut4 + w * nCompressed;

								for (uint32_t iRuleC = 0; iRuleC < nCompressed; iRuleC++) {
									uint32_t isMatch = lutc[iRuleC] & lutn[iRuleC];
									if (isMatch) {
										isMatch &= lute[iRuleC] & luts[iRuleC] & lutw[iRuleC];
										if (isMatch) {
											uint32_t iBit = 0;
											uint32_t mask = 1;
											while (!(isMatch & mask)) {
												iBit++;
												mask <<= 1;
											}
											state = output[(iRuleC << 5) + iBit];
											break;
										}
									}
								}

								*(nextRow + x) = state;

								// next column
								x++;
							}

							// handle right edge
							w = c;
							c = e;
							n = gridRow0[x];
							if (x == width - 1) {
								e = 0;
							} else {
								e = gridRow1[x + 1];
							}
							s = gridRow2[x];

							uint32_t *lutc = lut0 + c * nCompressed;
							uint32_t *lutn = lut1 + n * nCompressed;
							uint32_t *lute = lut2 + e * nCompressed;
							uint32_t *luts = lut3 + s * nCompressed;
							uint32_t *lutw = lut4 + w * nCompressed;
							uint8_t state = c;

							for (uint32_t iRuleC = 0; iRuleC < nCompressed; iRuleC++) {
								uint32_t isMatch = lutc[iRuleC] & lutn[iRuleC];
								if (isMatch) {
									isMatch &= lute[iRuleC] & luts[iRuleC] & lutw[iRuleC];
									if (isMatch) {
										uint32_t iBit = 0;
										uint32_t mask = 1;
										while (!(isMatch & mask)) {
											iBit++;
											mask <<= 1;
										}
										state = output[(iRuleC << 5) + iBit];
										break;
									}
								}
							}

							*(nextRow + x) = state;

							// load new row
							v128_t newCellsVec = wasm_v128_load(nextRow + leftX);

							// get original alive cells
							v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
							uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

							// get new alive cells
							v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
							uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// get new alive cells in correct order
							newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
							newAlive = wasm_i8x16_bitmask(newAliveVec);

							// update population
							population += __builtin_popcount(newAlive);

							// check if any cell was alive in the source
							anyAlive |= origAlive;

							if (newAlive) {
								colOccupied |= newAlive;
								rowOccupied |= rowIndex;
							}

							// next row
							y++;
							rowIndex >>= 1;
							gridRow1 += colourGridWidth;
							nextRow += colourGridWidth;
						}

						// update the column and row occupied cells
						columnOccupied16[leftX >> 4] |= colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											nextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											nextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											belowNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											belowNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											aboveNextTileRow[tw - 1] |= 1;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											aboveNextTileRow[tw + 1] |= (1 << 15);
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						rowOccupied16[th] |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
					rightX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
				rightX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}

EMSCRIPTEN_KEEPALIVE
// compute RuleTable rule next generation for von Neumann neighbourhood (row and cell level skip)
void nextGenerationRuleTableVN(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint32_t *const lut,
	const uint32_t lutSize,
	uint8_t *const output,
	const uint32_t nCompressed,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint16_t *const skipDirty,
	uint32_t *const skipState
) {
	// busy fallback: when most rows of the occupied tiles had to be computed in the last measured generation, the skip
	// bookkeeping costs more than it saves, so the plain kernel runs for skipState[6] generations; the skip state is then
	// rebuilt from scratch (skipState[0] no longer matches the counter) and the generation after the rebuild is measured again
	// skipState[6]: plain generations left, skipState[7]: current fallback length (doubles while the pattern stays busy)
	// an invalidation (skipState[0] = 0xffffffff) or a grid size change cancels a fallback in progress
	if (skipState[6] && skipState[0] != 0xffffffff && skipState[4] == width && skipState[5] == height) {
		skipState[6]--;
		nextGenerationRuleTableVNPlain(colourGrid, nextColourGrid, colourGridWidth, tileGrid16, nextTileGrid16, colourTileHistoryGrid,
			tileGridWidth, tileGridSize, diedGrid, columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, lut, lutSize, output, nCompressed,
			width, height, ySize, tileRows, tileCols, blankTileRow, blankTileRowWidth, blankColourRow, counter, bottomRightSet, bottomSet,
			topRightSet, topSet, bottomLeftSet, topLeftSet, leftSet, rightSet, shared);
		return;
	}
	skipState[6] = 0;

	// the per neighbour LUTs
	const uint32_t nOffset = lutSize / 5;
	const uint32_t *const lut0 = lut, *const lut1 = lut + nOffset, *const lut2 = lut + nOffset * 2, *const lut3 = lut + nOffset * 3, *const lut4 = lut + nOffset * 4;

	// if the next state of a cell whose neighbourhood is entirely state 0 is 0, then any 16 cell row segment with no
	// non-zero cells in or around it can be skipped
	const uint32_t skipEmpty = (ruleTableCellVN(lut0, lut1, lut2, lut3, lut4, output, nCompressed, 0, 0, 0, 0, 0) == 0);

	// change-driven tile skip
	// a cell's next state depends only on its von Neumann neighbourhood, so a tile whose cells and edge neighbours did not
	// change in the previous generation cannot change in this one; its cells are then already correct in the destination
	// buffer (which holds the previous generation) so nothing is written, and its bookkeeping is replayed from a cache
	// cell granularity: only the cells whose von Neumann neighbourhood changed are computed
	// skipDirty: 2 * tileRows * tileCols uint16, two dirty maps used alternately by counter parity; each entry is a
	// 16 bit mask of the tile's rows that may change (bit r = row r)
	// skipState: SKIP_HEADER words, then 3 words per tile (only the start is used: the last combined totals, see below), then
	// SKIP_GROUP_WORDS words per 16 tile group, then 8 words per tile (16 uint16 row alive masks), then 2 x 8 words per
	// tile (two maps by counter parity: per row a 16 bit mask of the cells that may change, bit i = column i; a dirty
	// row with an empty mask means the whole row), then 4 words per tile of tile contributions (see below)
	// header: [0] expected counter, [1] [2] [3] rule and kernel identity, [4] width, [5] height, [6] [7] busy fallback
	// to invalidate after any external change to the grid (edit, paste, reset, undo, wrap) set skipState[0] = 0xffffffff;
	// to mark cells instead, set the rows' bits in the map the next generation reads (skipDirty + (counter & 1) * tiles)
	// and clear or fill the rows' cell masks (0 or 0xffff = whole row)
	const uint32_t numTiles = tileRows * tileCols;
	// row granularity: each tile's dirty entry is a 16 bit mask of the rows that may change (bit r = row r of the tile)
	uint16_t *const dirtyCur = skipDirty + (counter & 1) * numTiles;
	uint16_t *const dirtyNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	// the 3 words per tile after the header hold the last combined totals, reused while no tile's occupancy changes:
	// [0] generations without an occupancy change (SKIP_STABLE = saved totals valid), [1] population, [2..5] bounding box,
	// then the tile grid they were made from, the next tile grid, and the column and row occupancy
	uint16_t *const lastTiles = (uint16_t *)(tileCache + 6), *const lastNext = lastTiles + tileGridSize;
	uint16_t *const lastCol = lastNext + tileGridSize, *const lastRow = lastCol + columnOccupiedWidth;
	uint32_t *const groupCache = tileCache + 3 * numTiles;
	// per tile, per row: the row's alive bits (in colOccupied order) when it was last computed
	uint16_t *const rowCache = (uint16_t *)(groupCache + tileGridSize * SKIP_GROUP_WORDS);
	// per tile, per row: a 16 bit mask of the cells (bit i = column i) that may change, in two maps used alternately;
	// a dirty row with an empty mask means the whole row (set from outside the iterator)
	uint16_t *const colMask = rowCache + numTiles * 16;
	uint16_t *const cmCur = colMask + (counter & 1) * numTiles * 16;
	uint16_t *const cmNext = colMask + ((counter & 1) ^ 1) * numTiles * 16;
	// per tile, what the tile contributed when it was last computed (an empty tile contributes nothing): population,
	// column and row occupancy, and its bits in the group's next tile set, the groups below and above, and spill flags
	// (4 words per tile after the cell masks: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words in all)
	uint32_t *const tPop = (uint32_t *)(colMask + 2 * numTiles * 16);
	uint16_t *const tCol = (uint16_t *)(tPop + numTiles), *const tRow = tCol + numTiles, *const tNext = tRow + numTiles;
	uint16_t *const tBelow = tNext + numTiles, *const tAbove = tBelow + numTiles;
	uint8_t *const tSpill = (uint8_t *)(tAbove + numTiles);

	// per row of tiles, which groups have a marked tile (bit tw = group tw), in two maps used alternately (after the tile
	// contributions: SKIP_HEADER + 31 * tiles + SKIP_GROUP_WORDS * tileGridSize words from the start, 4 words per tile row)
	uint64_t *const groupMarks = (uint64_t *)(tileCache + 31 * numTiles + SKIP_GROUP_WORDS * tileGridSize);
	uint64_t *const gmCur = groupMarks + (counter & 1) * tileRows;
	uint64_t *const gmNext = groupMarks + ((counter & 1) ^ 1) * tileRows;

	uint32_t fresh = 0, work8 = 0, occRows = 0;
	if (skipState[0] != counter || skipState[1] != (uint32_t)lut || skipState[2] != (uint32_t)output || skipState[3] != (nCompressed | (3u << 28)) || skipState[4] != width || skipState[5] != height) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		fresh = 1;
		memset(dirtyCur, 0xff, numTiles * sizeof(*dirtyCur));
		memset(gmCur, 0xff, tileRows * sizeof(*gmCur));
		memset(gmNext, 0, tileRows * sizeof(*gmNext));
		// tiles outside the tile set are empty, so a zeroed tile cache is right for every tile not computed in this
		// generation (a stale entry would be replayed if such a tile later joined the tile set without changing)
		memset(tileCache, 0, 3 * numTiles * sizeof(*tileCache));
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		memset(rowCache, 0, numTiles * 16 * sizeof(*rowCache));
		memset(dirtyNext, 0, numTiles * sizeof(*dirtyNext));
		memset(colMask, 0, 2 * numTiles * 16 * sizeof(*colMask));
		memset(tPop, 0, 4 * numTiles * sizeof(*tPop));
		skipState[1] = (uint32_t)lut;
		skipState[2] = (uint32_t)output;
		skipState[3] = (nCompressed | (3u << 28));
		skipState[4] = width;
		skipState[5] = height;
	}
	// (the current maps are cleared as they are consumed, so the next maps start empty)

	// population statistics
	uint32_t population = 0, births = 0, deaths = 0, anyDied = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);

	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// the totals can be reused if the tile grid is the one they were made from and no tile's occupancy changes below
	// (once settled the tile grids cannot have changed so there is no need to check)
	const uint32_t settled = tileCache[0] == SKIP_SETTLED;
	const uint32_t sameTiles = settled || (tileCache[0] >= SKIP_STABLE && !memcmp(tileGrid, lastTiles, tileGridSize * sizeof(*tileGrid)));
	uint32_t occupancyChanged = 0;

	// if they cannot be reused then the totals are made in the first pass
	if (!sameTiles) {
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
	}

	// first pass: compute the cells that may change, and update the cached contributions of any tile whose occupancy changed
	uint32_t bottomY = 0;
	for (uint32_t th = 0; th < tileRows; th++) {
		uint16_t *const tileRow = tileGrid + th * tileGridWidth;
		const uint64_t marks = gmCur[th];
		gmCur[th] = 0;
		if (sameTiles) {
			// nothing to do for a row with no marked tile
			if (!marks) {
				bottomY += ySize;
				continue;
			}
		}
		uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *const diedRow = diedGrid + th * tileGridWidth;
		// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
		uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
		uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// (with an unchanged tile grid only the marked groups need looking at)
			if (sameTiles && !((marks >> tw) & 1)) continue;
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const uint16_t *const gd = dirtyCur + groupTile;
			const v128_t gdLo = wasm_v128_load(gd), gdHi = wasm_v128_load(gd + 8);
			const uint32_t gdirty = wasm_v128_any_true(wasm_v128_or(gdLo, gdHi));
			// (with an unchanged tile grid every group's cache is up to date unless one of its tiles is marked)
			if (!gdirty && sameTiles) continue;

			const uint32_t tiles = tileRow[tw];
			if (!(tiles | gdirty)) {
				// empty group
				diedRow[tw] = 0;
				continue;
			}

			// group cache: [0] valid, [1] tiles word, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
			const uint32_t cached = gc[0] && gc[1] == tiles;
			if (gdirty || (tiles && !cached)) {
				const uint32_t laneDirty = wasm_i16x8_bitmask(wasm_i16x8_ne(gdLo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(gdHi, zeroVec)) << 8);
				const uint32_t dirtyBits = __builtin_bitreverse32(laneDirty) >> 16;
				uint32_t diedTiles = 0, groupChanged = 0;
				occRows += 16 * __builtin_popcount(tiles);

				// compute each tile of the set that may change (tile bit b is lane 15 - b)
				for (uint32_t work = tiles & dirtyBits; work; work &= work - 1) {
					const int32_t bit = __builtin_ctz(work);
					const uint32_t tx = (tw << 4) + (15 - bit), leftX = tx * xSize;
					const uint32_t ti = groupTile + (15 - bit);
					const uint32_t dmask = dirtyCur[ti];
					uint16_t *const rc = rowCache + 16 * ti;
					uint16_t *const cmTile = cmCur + 16 * ti;
					uint32_t anyAlive = 0, tileChanged = 0;
	
					// compute only the dirty rows
					for (uint32_t dm2 = dmask; dm2; dm2 &= dm2 - 1) {
						const uint32_t r = __builtin_ctz(dm2);
						const uint32_t y = bottomY + r;
						const uint8_t *const r1 = grid + y * colourGridWidth + leftX;
						const uint8_t *const r0 = (y > 0) ? r1 - colourGridWidth : blankColourRow + leftX;
						const uint8_t *const r2 = (y < height - 1) ? r1 + colourGridWidth : blankColourRow + leftX;
						uint8_t *const nr = nextGrid + y * colourGridWidth + leftX;
						uint32_t cm = cmTile[r], rowChg = 0, wholeRow = 1;

						if (cm && __builtin_popcount(cm) <= 6) {
							// only the cells whose neighbourhood changed; the others already hold their value
							uint32_t flips = 0;
							work8 += 4;
							do {
								const uint32_t i = __builtin_ctz(cm);
								cm &= cm - 1;
								const uint32_t n = r0[i], s = r2[i], c = r1[i];
								const uint32_t w = (leftX + i) ? r1[(int32_t)i - 1] : 0, e = (leftX + i + 1 < width) ? r1[i + 1] : 0;
								const uint32_t v = ruleTableCellVN(lut0, lut1, lut2, lut3, lut4, output, nCompressed, c, n, e, s, w);
								nr[i] = (uint8_t)v;
								rowChg |= (uint32_t)(v != c) << i;
								flips |= (uint32_t)(!v != !c);
							} while (cm);
							// the row's occupancy, births and deaths only need work if a cell went to or from state 0
							wholeRow = flips;
						} else {
							const v128_t origCellsVec = wasm_v128_load(r1);
							work8 += 9;
							const uint32_t westCell = leftX ? r1[-1] : 0, eastCell = (leftX + 16 < width) ? r1[16] : 0;
							if (skipEmpty && !((westCell | eastCell) || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(wasm_v128_load(r0), origCellsVec), wasm_v128_load(r2))))) {
								// every cell's neighbourhood is all zero so every next state is zero
								wasm_v128_store(nr, zeroVec);
							} else {
								// 16 independent cell computations, fully unrolled so they overlap
								uint32_t w = westCell, c = r1[0];
								#pragma clang loop unroll(full)
								for (uint32_t i = 0; i < 16; i++) {
									const uint32_t n = r0[i], s = r2[i], e = (i < 15) ? r1[i + 1] : eastCell;
									nr[i] = ruleTableCellVN(lut0, lut1, lut2, lut3, lut4, output, nCompressed, c, n, e, s, w);
									w = c;
									c = e;
								}
							}
							rowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), origCellsVec));
						}

						// note any change in this row of the tile
						if (rowChg) {
							// von Neumann: a changed cell affects itself, its east and west neighbours (this row) and the
							// cells directly above and below
							uint16_t *const cn = cmNext + 16 * ti;
							uint32_t dn = 1u << r;
							cn[r] |= (uint16_t)(rowChg | (rowChg << 1) | (rowChg >> 1));
							if (r > 0) { dn |= 1u << (r - 1); cn[r - 1] |= (uint16_t)rowChg; }
							else if (th > 0) { dirtyNext[ti - tileCols] |= 0x8000; gmNext[th - 1] |= 1ull << tw; cmNext[16 * (ti - tileCols) + 15] |= (uint16_t)rowChg; }
							if (r < 15) { dn |= 1u << (r + 1); cn[r + 1] |= (uint16_t)rowChg; }
							else if (th < tileRows - 1) { dirtyNext[ti + tileCols] |= 1; gmNext[th + 1] |= 1ull << tw; cmNext[16 * (ti + tileCols)] |= (uint16_t)rowChg; }
							dirtyNext[ti] |= (uint16_t)dn; gmNext[th] |= 1ull << tw;
							if ((rowChg & 1) && tx > 0) { dirtyNext[ti - 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx - 1) >> 4); cmNext[16 * (ti - 1) + r] |= 0x8000; }
							if ((rowChg & 0x8000) && tx < tileCols - 1) { dirtyNext[ti + 1] |= (uint16_t)(1 << r); gmNext[th] |= 1ull << ((tx + 1) >> 4); cmNext[16 * (ti + 1) + r] |= 1; }
						}

						if (wholeRow) {
							// get original and new alive cells
							const uint32_t origAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(r1), zeroVec));
							const uint32_t newAlive = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nr), zeroVec));
							// cached in column occupied order
							const uint32_t newOcc = __builtin_bitreverse32(newAlive) >> 16;

							// update births and deaths
							births += __builtin_popcount(newAlive & ~origAlive);
							deaths += __builtin_popcount(origAlive & ~newAlive);

							// does the tile's occupancy change?
							tileChanged |= (origAlive ^ newAlive) | (newOcc ^ rc[r]);
							rc[r] = (uint16_t)newOcc;

							// check if any cell was alive in the source (rows without a change of occupancy cannot decide this)
							anyAlive |= origAlive;
						}
					}

					// consumed: clear this tile's marks in the current maps
					dirtyCur[ti] = 0;
					wasm_v128_store(cmTile, zeroVec);
					wasm_v128_store(cmTile + 8, zeroVec);

					if (tileChanged) {
						uint32_t nextTiles = 0, belowNextTiles = 0, aboveNextTiles = 0, gSpill = 0;
						uint32_t colOccupied = 0, rowOccupied = 0, neighbours = 0, tilePop = 0;
						groupChanged = 1;
						// the tile's bookkeeping from its 16 cached rows
						{
							const v128_t lo = wasm_v128_load(rc), hi = wasm_v128_load(rc + 8);
							const v128_t pc = wasm_i8x16_add(wasm_i8x16_popcnt(lo), wasm_i8x16_popcnt(hi));
							const v128_t p32 = wasm_u32x4_extadd_pairwise_u16x8(wasm_u16x8_extadd_pairwise_u8x16(pc));
							tilePop = wasm_u32x4_extract_lane(p32, 0) + wasm_u32x4_extract_lane(p32, 1) + wasm_u32x4_extract_lane(p32, 2) + wasm_u32x4_extract_lane(p32, 3);
							const v128_t o = wasm_v128_or(lo, hi);
							uint64_t o64 = wasm_u64x2_extract_lane(o, 0) | wasm_u64x2_extract_lane(o, 1);
							o64 |= o64 >> 32; o64 |= o64 >> 16;
							colOccupied = (uint32_t)o64 & 0xffff;
							const uint32_t occ = wasm_i16x8_bitmask(wasm_i16x8_ne(lo, zeroVec)) | (wasm_i16x8_bitmask(wasm_i16x8_ne(hi, zeroVec)) << 8);
							rowOccupied = __builtin_bitreverse32(occ) >> 16;
						}

						tPop[ti] = tilePop;
						// the tile's column and row occupied cells
						tCol[ti] = (uint16_t)colOccupied;
						tRow[ti] = (uint16_t)rowOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											gSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											gSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// the tile's contribution to the group's next tile sets
						tNext[ti] = (uint16_t)nextTiles;
						tBelow[ti] = (uint16_t)belowNextTiles;
						tAbove[ti] = (uint16_t)aboveNextTiles;
						tSpill[ti] = (uint8_t)gSpill;
					}
				}

				// drop marks on tiles of the group outside the tile set (they are not computed)
				for (uint32_t out = dirtyBits & ~tiles; out; out &= out - 1) {
					const uint32_t t2 = groupTile + (15 - __builtin_ctz(out));
					dirtyCur[t2] = 0; wasm_v128_store(cmCur + 16 * t2, zeroVec); wasm_v128_store(cmCur + 16 * t2 + 8, zeroVec);
				}

				if (groupChanged || (tiles && !cached)) {
					occupancyChanged = 1;
					// combine the contributions of the tiles in the set (lane k is tile bit 15 - k)
					const v128_t tilesVec = wasm_i16x8_splat((int16_t)tiles);
					const v128_t laneLo = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(32768, 16384, 8192, 4096, 2048, 1024, 512, 256)), zeroVec);
					const v128_t laneHi = wasm_i16x8_ne(wasm_v128_and(tilesVec, wasm_u16x8_make(128, 64, 32, 16, 8, 4, 2, 1)), zeroVec);
					#define LV_OR16(arr) ({ const v128_t o_ = wasm_v128_or(wasm_v128_and(wasm_v128_load((arr) + groupTile), laneLo), wasm_v128_and(wasm_v128_load((arr) + groupTile + 8), laneHi)); \
						const v128_t o2_ = wasm_v128_or(o_, wasm_i32x4_shuffle(o_, o_, 2, 3, 0, 1)); const v128_t o3_ = wasm_v128_or(o2_, wasm_i32x4_shuffle(o2_, o2_, 1, 0, 3, 2)); \
						(uint32_t)(wasm_u16x8_extract_lane(o3_, 0) | wasm_u16x8_extract_lane(o3_, 1)); })
					const uint32_t nextTiles = LV_OR16(tNext), belowNextTiles = LV_OR16(tBelow), aboveNextTiles = LV_OR16(tAbove), gRow = LV_OR16(tRow);
					#undef LV_OR16
					const v128_t gColLo = wasm_v128_and(wasm_v128_load(tCol + groupTile), laneLo), gColHi = wasm_v128_and(wasm_v128_load(tCol + groupTile + 8), laneHi);
					uint32_t gPop, gSpill;
					{
						const v128_t m0 = wasm_i32x4_extend_low_i16x8(laneLo), m1 = wasm_i32x4_extend_high_i16x8(laneLo), m2 = wasm_i32x4_extend_low_i16x8(laneHi), m3 = wasm_i32x4_extend_high_i16x8(laneHi);
						v128_t p = wasm_i32x4_add(wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile), m0), wasm_v128_and(wasm_v128_load(tPop + groupTile + 4), m1)),
							wasm_i32x4_add(wasm_v128_and(wasm_v128_load(tPop + groupTile + 8), m2), wasm_v128_and(wasm_v128_load(tPop + groupTile + 12), m3)));
						p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 2, 3, 0, 1)); p = wasm_i32x4_add(p, wasm_i32x4_shuffle(p, p, 1, 0, 3, 2));
						gPop = wasm_u32x4_extract_lane(p, 0);
						v128_t sp = wasm_v128_and(wasm_v128_load(tSpill + groupTile), wasm_i8x16_narrow_i16x8(laneLo, laneHi));
						sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 2, 3, 0, 1)); sp = wasm_v128_or(sp, wasm_i32x4_shuffle(sp, sp, 1, 0, 3, 2));
						const uint32_t s4 = wasm_u32x4_extract_lane(sp, 0);
						gSpill = (s4 | (s4 >> 8) | (s4 >> 16) | (s4 >> 24)) & 0xff;
					}

					gc[0] = 1; gc[1] = tiles; gc[2] = gPop; gc[3] = gRow; gc[4] = nextTiles; gc[5] = belowNextTiles;
					gc[6] = aboveNextTiles; gc[7] = gSpill; gc[8] = diedTiles;
					wasm_v128_store(gc + 9, gColLo); wasm_v128_store(gc + 13, gColHi);
				}
			}

			// add the group to the totals
			if (!sameTiles) {
				if (tiles) anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
				else diedRow[tw] = 0;
			}
		}

		// next tile rows
		bottomY += ySize;
	}

	if (!sameTiles) {
		// the totals were made in the first pass
	} else if (!occupancyChanged) {
		// every tile contributes what it did last time: so do the totals (and no tile died)
		if (!settled) {
			memcpy(nextTileGrid, lastNext, tileGridSize * sizeof(*nextTileGrid));
			memset(diedGrid, 0, tileGridSize * sizeof(*diedGrid));
		}
		memcpy(columnOccupied16, lastCol, columnOccupiedWidth * sizeof(*columnOccupied16));
		memcpy(rowOccupied16, lastRow, rowOccupiedWidth * sizeof(*rowOccupied16));
		population = tileCache[1];
	} else {
		// second pass: combine the cached contributions of every group
		memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));
		memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));
		memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));
		for (uint32_t th = 0; th < tileRows; th++) {
			const uint16_t *const tileRow = tileGrid + th * tileGridWidth;
			uint16_t *const nextTileRow = nextTileGrid + th * tileGridWidth;
			uint16_t *const diedRow = diedGrid + th * tileGridWidth;
			// (the rows below and above are the blank row at the grid edges, which is cleared at the end)
			uint16_t *const belowNextTileRow = (th > 0) ? nextTileRow - tileGridWidth : blankTileRow;
			uint16_t *const aboveNextTileRow = (th < tileRows - 1) ? nextTileRow + tileGridWidth : blankTileRow;
			for (uint32_t tw = 0; tw < tileCols16; tw++) {
				uint32_t *const gc = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;
				if (!tileRow[tw]) { diedRow[tw] = 0; continue; }
				anyDied |= addSkipGroup(gc, tw, nextTileRow, belowNextTileRow, aboveNextTileRow, diedRow, columnOccupied16, rowOccupied16 + th, &population);
			}
		}
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died (if any did)
	if (anyDied) {
		clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);
	}

	// set the history tile grid to the colour tile grid (once settled it already includes both)
	if (!settled || occupancyChanged) {
		uint32_t y = 0;
		for (; y + 8 <= tileGridSize; y += 8) {
			wasm_v128_store(colourTileHistoryGrid + y, wasm_v128_or(wasm_v128_load(colourTileHistoryGrid + y), wasm_v128_or(wasm_v128_load(tileGrid + y), wasm_v128_load(nextTileGrid + y))));
		}
		for (; y < tileGridSize; y++) colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// decide whether to fall back to the plain kernel (never on a rebuild generation, where every row is computed):
	// work8 is the measured cost of the rows computed, in eighths of a plain kernel row (4 for a row with a few cells to
	// compute, 9 for a whole row), so fall back when it is more than the plain kernel's cost, which is every occupied row
	if (!fresh) {
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			// only the groups that were not skipped have been counted so far: count them all
			occRows = 0;
			for (uint32_t i = 0; i < tileGridSize; i++) occRows += 16 * __builtin_popcount(tileGrid[i]);
		}
		if (occRows >= SKIP_BUSY_MIN_ROWS && work8 > occRows * 8) {
			skipState[7] = skipState[7] ? (skipState[7] < SKIP_BUSY_MAX ? skipState[7] * 2 : SKIP_BUSY_MAX) : SKIP_BUSY_START;
			skipState[6] = skipState[7];
		} else {
			skipState[7] = 0;
		}
	}

	// return data to JS
	skipState[0] = counter + 1;

	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	if (sameTiles && !occupancyChanged) {
		for (uint32_t i = 0; i < 4; i++) shared[i] = tileCache[2 + i];
		if (tileCache[0] < SKIP_SETTLED) tileCache[0]++;
	} else {
		(void) updateBoundingBoxSIMD(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
		// save the totals once occupancy has been stable for a few generations: while it keeps changing they would not be
		// reused, and saving them would cost more than it gains
		tileCache[0] = occupancyChanged ? 0 : (tileCache[0] < SKIP_STABLE ? tileCache[0] + 1 : SKIP_STABLE);
		if (tileCache[0] == SKIP_STABLE) {
			tileCache[1] = population;
			for (uint32_t i = 0; i < 4; i++) tileCache[2 + i] = shared[i];
			memcpy(lastTiles, tileGrid, tileGridSize * sizeof(*lastTiles));
			memcpy(lastNext, nextTileGrid, tileGridSize * sizeof(*lastNext));
			memcpy(lastCol, columnOccupied16, columnOccupiedWidth * sizeof(*lastCol));
			memcpy(lastRow, rowOccupied16, rowOccupiedWidth * sizeof(*lastRow));
		}
	}
}


EMSCRIPTEN_KEEPALIVE
// compute RuleLoader rule next generation for hexagonal neighbourhood using 1 bit lookup
void nextGenerationRuleLoaderHexLookup1(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint8_t *const skipDirty,
	uint32_t *const skipState
) {
	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// next state of a cell whose hexagonal neighbourhood is entirely state 0
	// if this is 0 then any 16 cell row segment with no non-zero cells in or around it can be skipped
	const uint32_t zeroState = lookup[0];
	const uint32_t skipEmpty = (zeroState == 0);

	// change-driven tile skip
	// a cell's next state depends only on its hexagonal neighbourhood, so a tile that was processed (or skipped) in the
	// previous generation, and in which neither its own cells nor any neighbouring cell inside its neighbourhood changed,
	// cannot change in this generation; the destination buffer then already holds its cells (they are the same as the source)
	// so nothing is written and its bookkeeping is replayed from a cache
	// skipDirty: 2 * tileRows * tileCols bytes, two maps used alternately by counter parity; each byte has SKIP_PROCESSED set
	// if the tile was processed or skipped in the generation that wrote the map and SKIP_DIRTY set if it or a neighbour changed
	// skipState: SKIP_HEADER words, then SKIP_TILE_WORDS per tile, then SKIP_GROUP_WORDS per 16 tile group
	// header: [0] expected counter, [1] [2] [3] rule identity, [4] width, [5] height, [6] kernel, [7] rule identity
	// any change to the grid made outside the iterator must set skipState[0] = 0xffffffff (or mark the affected tiles dirty)
	const uint32_t numTiles = tileRows * tileCols;
	const uint8_t *const skipCur = skipDirty + (counter & 1) * numTiles;
	uint8_t *const skipNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	uint32_t *const groupCache = tileCache + SKIP_TILE_WORDS * numTiles;

	if (skipState[0] != counter || skipState[1] != (uint32_t)lookup || skipState[2] != 0 || skipState[3] != 0
		|| skipState[4] != width || skipState[5] != height || skipState[6] != 15 || skipState[7] != 0) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		memset((uint8_t *)skipCur, SKIP_DIRTY, numTiles);
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		skipState[1] = (uint32_t)lookup;
		skipState[2] = 0;
		skipState[3] = 0;
		skipState[4] = width;
		skipState[5] = height;
		skipState[6] = 15;
		skipState[7] = 0;
	}
	memset(skipNext, 0, numTiles);

	// lane i of a 16 tile group is tile bit 15 - i
	const v128_t laneByteVec = wasm_u8x16_make(1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0);
	const v128_t laneBitVec = wasm_u8x16_make(128, 64, 32, 16, 8, 4, 2, 1, 128, 64, 32, 16, 8, 4, 2, 1);
	const v128_t processedVec = wasm_u8x16_splat(SKIP_PROCESSED);


	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// the group's tiles that were processed or skipped last generation with no change in or around them
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const v128_t tileLaneVec = wasm_v128_any_true(wasm_v128_and(wasm_i8x16_swizzle(wasm_i16x8_splat(tiles), laneByteVec), laneBitVec)) ?
				wasm_i8x16_ne(wasm_v128_and(wasm_i8x16_swizzle(wasm_i16x8_splat(tiles), laneByteVec), laneBitVec), zeroVec) : zeroVec;
			const uint32_t groupClean = wasm_i8x16_all_true(wasm_v128_or(wasm_i8x16_eq(wasm_v128_load(skipCur + groupTile), processedVec), wasm_v128_not(tileLaneVec)));

			// group cache: [0] valid, [1] tiles, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const groupEntry = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;

			// check if any are occupied
			if (tiles && groupClean && groupEntry[0] && groupEntry[1] == tiles) {
				// no tile in the group can change: replay the group's cached effects
				population += groupEntry[2];
				rowOccupied16[th] |= groupEntry[3];
				for (uint32_t k = 0; k < 8; k++) {
					columnOccupied16[(tw << 4) + 2 * k] |= groupEntry[9 + k] & 0xffff;
					columnOccupied16[(tw << 4) + 2 * k + 1] |= groupEntry[9 + k] >> 16;
				}
				nextTileRow[tw] |= groupEntry[4];
				if (th > 0) {
					belowNextTileRow[tw] |= groupEntry[5];
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= groupEntry[6];
				}
				const uint32_t spill = groupEntry[7];
				if (spill) {
					if (spill & 1) nextTileRow[tw - 1] |= 1;
					if (spill & 2) nextTileRow[tw + 1] |= (1 << 15);
					if (spill & 4) belowNextTileRow[tw - 1] |= 1;
					if (spill & 8) belowNextTileRow[tw + 1] |= (1 << 15);
					if (spill & 16) aboveNextTileRow[tw - 1] |= 1;
					if (spill & 32) aboveNextTileRow[tw + 1] |= (1 << 15);
				}
				diedTiles = groupEntry[8];

				// the group's tiles were skipped this generation
				wasm_v128_store(skipNext + groupTile, wasm_v128_or(wasm_v128_load(skipNext + groupTile), wasm_v128_and(tileLaneVec, processedVec)));

				// next tile columns
				leftX += xSize << 4;
			} else if (tiles) {
				// the group's effects are collected locally, applied at the end and cached
				uint32_t nextTiles = 0;
				uint32_t belowNextTiles = 0;
				uint32_t aboveNextTiles = 0;
				uint32_t groupRow = 0;
				uint32_t groupSpill = 0;
				uint16_t groupCol[16] = {0};
				const uint32_t groupPopBefore = population;

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// tile cache: [0] population, [1] colOccupied | rowOccupied << 16, [2] anyAlive
						const uint32_t skipX = (tw << 4) + (15 - bit);
						const uint32_t skipTile = th * tileCols + skipX;
						uint32_t *const tileEntry = tileCache + SKIP_TILE_WORDS * skipTile;

						if (skipCur[skipTile] == SKIP_PROCESSED) {
							// neither this tile nor its neighbours changed last generation so the tile cannot change, and the
							// destination already holds its cells: replay the cached bookkeeping (there are no births or deaths)
							population += tileEntry[0];
							colOccupied = tileEntry[1] & 0xffff;
							rowOccupied = tileEntry[1] >> 16;
							anyAlive = tileEntry[2];
							skipNext[skipTile] |= SKIP_PROCESSED;
						} else {
							// lanes in which any cell of this tile changed
							v128_t changedVec = zeroVec;
							const uint32_t popBefore = population;

							// process the bottom row of the tile
							uint32_t rowIndex = 32768;

							// whether the cell to the right of the tile is inside the grid
							const uint32_t hasEast = (leftX + 16 < width);

							const uint32_t hasWest = (leftX > 0);

							// process each row of the tile
							const uint8_t *gridRow1 = grid + bottomY * colourGridWidth + leftX;
							uint8_t *nextRow = nextGrid + bottomY * colourGridWidth + leftX;

							// blank row aligned with this tile so the corner cells can be read at the grid edges
							const uint8_t *blankRow = blankColourRow + leftX;

							for (uint32_t y = bottomY; y < topY; y++) {
								// get the rows above and below handling the grid edges
								const uint8_t *gridRow0 = (y > 0) ? gridRow1 - colourGridWidth : blankRow;
								const uint8_t *gridRow2 = (y < height - 1) ? gridRow1 + colourGridWidth : blankRow;

								// get the 16 cells in this row and the rows above and below
								const v128_t origCellsVec = wasm_v128_load(gridRow1);
								const v128_t aboveCellsVec = wasm_v128_load(gridRow0);
								const v128_t belowCellsVec = wasm_v128_load(gridRow2);

								// get the cells either side of the three rows
								const uint32_t westCell = hasWest ? gridRow1[-1] : 0;
								const uint32_t eastCell = hasEast ? gridRow1[16] : 0;
								const uint32_t aboveWestCell = hasWest ? gridRow0[-1] : 0;
								const uint32_t aboveEastCell = hasEast ? gridRow0[16] : 0;
								const uint32_t belowWestCell = hasWest ? gridRow2[-1] : 0;
								const uint32_t belowEastCell = hasEast ? gridRow2[16] : 0;
								const uint32_t edgeCells = westCell | eastCell | aboveWestCell | aboveEastCell | belowWestCell | belowEastCell;

								if (skipEmpty && !(edgeCells || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(aboveCellsVec, origCellsVec), belowCellsVec)))) {
									// every cell's neighbourhood is all zero so every next state is zero
									// there are no births, deaths or population and no occupancy to record
									wasm_v128_store(nextRow, zeroVec);
								} else {
									v128_t newCellsVec;

									// compute the next state for each of the 16 cells
									// (ne is only used to shift into n since the hexagonal neighbourhood has no ne or sw)
									// the loop is fully unrolled with no branches so the 16 independent lookups can overlap
									uint32_t nw = aboveWestCell, n = gridRow0[0];
									uint32_t w = westCell, c = gridRow1[0];
									uint32_t s = gridRow2[0];

									#pragma clang loop unroll(full)
									for (uint32_t i = 0; i < 16; i++) {
										const uint32_t ne = (i < 15) ? gridRow0[i + 1] : aboveEastCell;
										const uint32_t e = (i < 15) ? gridRow1[i + 1] : eastCell;
										const uint32_t se = (i < 15) ? gridRow2[i + 1] : belowEastCell;
										nextRow[i] = lookup[c | (s << 1) | (e << 2) | (w << 3) | (n << 4) | (se << 5) | (nw << 6)];

										// shift neighbourhood left
										nw = n;
										n = ne;
										w = c;
										c = e;
										s = se;
									}

									// load new row
									newCellsVec = wasm_v128_load(nextRow);

									// note which cells in this row changed
									changedVec = wasm_v128_or(changedVec, wasm_i8x16_ne(newCellsVec, origCellsVec));

									// get original alive cells
									v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
									uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

									// get new alive cells
									v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
									uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

									// update births and deaths
									births += __builtin_popcount(newAlive & ~origAlive);
									deaths += __builtin_popcount(origAlive & ~newAlive);

									// get new alive cells in correct order
									newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
									newAlive = wasm_i8x16_bitmask(newAliveVec);

									// update population
									population += __builtin_popcount(newAlive);

									// check if any cell was alive in the source
									anyAlive |= origAlive;

									if (newAlive) {
										colOccupied |= newAlive;
										rowOccupied |= rowIndex;
									}
								}

								// next row
								rowIndex >>= 1;
								gridRow1 += colourGridWidth;
								nextRow += colourGridWidth;
							}

							// save the bookkeeping for when the tile is skipped
							tileEntry[0] = population - popBefore;
							tileEntry[1] = colOccupied | (rowOccupied << 16);
							tileEntry[2] = anyAlive;

							const uint32_t changed = wasm_i8x16_bitmask(changedVec);
							if (changed) {
								// which cells in the first and last rows changed
								const uint32_t tileOffset = bottomY * colourGridWidth + leftX;
								const uint32_t lastOffset = tileOffset + (ySize - 1) * colourGridWidth;
								const uint32_t firstRowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nextGrid + tileOffset), wasm_v128_load(grid + tileOffset)));
								const uint32_t lastRowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nextGrid + lastOffset), wasm_v128_load(grid + lastOffset)));

								// mark this tile, and each neighbouring tile whose neighbourhood includes a changed cell, to be processed
								// next generation
								skipNext[skipTile] |= SKIP_PROCESSED | SKIP_DIRTY;
								const uint32_t hasLeft = (skipX > 0), hasRight = (skipX < tileCols - 1);
								const uint32_t hasBelow = (th > 0), hasAbove = (th < tileRows - 1);
								if ((changed & 1) && hasLeft) skipNext[skipTile - 1] |= SKIP_DIRTY;
								if ((changed & 0x8000) && hasRight) skipNext[skipTile + 1] |= SKIP_DIRTY;
								if (firstRowChg && hasBelow) skipNext[skipTile - tileCols] |= SKIP_DIRTY;
								if (lastRowChg && hasAbove) skipNext[skipTile + tileCols] |= SKIP_DIRTY;
								// hexagonal: a cell's neighbourhood includes the cells at (x - 1, y - 1) and (x + 1, y + 1) but not the other
								// two diagonals, so the bottom left corner affects the tile below left and the top right corner the tile above right
								if ((firstRowChg & 1) && hasBelow && hasLeft) skipNext[skipTile - tileCols - 1] |= SKIP_DIRTY;
								if ((lastRowChg & 0x8000) && hasAbove && hasRight) skipNext[skipTile + tileCols + 1] |= SKIP_DIRTY;
							} else {
								skipNext[skipTile] |= SKIP_PROCESSED;
							}
						}

						// update the column and row occupied cells
						groupCol[15 - bit] = colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						groupRow |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}

				// apply the occupancy and the tiles set in the neighbouring groups
				rowOccupied16[th] |= groupRow;
				for (uint32_t k = 0; k < 16; k++) {
					columnOccupied16[(tw << 4) + k] |= groupCol[k];
				}
				if (groupSpill) {
					if (groupSpill & 1) nextTileRow[tw - 1] |= 1;
					if (groupSpill & 2) nextTileRow[tw + 1] |= (1 << 15);
					if (groupSpill & 4) belowNextTileRow[tw - 1] |= 1;
					if (groupSpill & 8) belowNextTileRow[tw + 1] |= (1 << 15);
					if (groupSpill & 16) aboveNextTileRow[tw - 1] |= 1;
					if (groupSpill & 32) aboveNextTileRow[tw + 1] |= (1 << 15);
				}

				// cache the group's effects for when every tile in it is skipped
				groupEntry[0] = 1;
				groupEntry[1] = tiles;
				groupEntry[2] = population - groupPopBefore;
				groupEntry[3] = groupRow;
				groupEntry[4] = nextTiles;
				groupEntry[5] = belowNextTiles;
				groupEntry[6] = aboveNextTiles;
				groupEntry[7] = groupSpill;
				groupEntry[8] = diedTiles;
				for (uint32_t k = 0; k < 8; k++) {
					groupEntry[9 + k] = groupCol[2 * k] | ((uint32_t)groupCol[2 * k + 1] << 16);
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// the next call continues from this generation
	skipState[0] = counter + 1;

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}


EMSCRIPTEN_KEEPALIVE
// compute RuleLoader rule next generation for hexagonal neighbourhood using 2 bit lookup
void nextGenerationRuleLoaderHexLookup2(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint8_t *const skipDirty,
	uint32_t *const skipState
) {
	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// next state of a cell whose hexagonal neighbourhood is entirely state 0
	// if this is 0 then any 16 cell row segment with no non-zero cells in or around it can be skipped
	const uint32_t zeroState = lookup[0];
	const uint32_t skipEmpty = (zeroState == 0);

	// change-driven tile skip
	// a cell's next state depends only on its hexagonal neighbourhood, so a tile that was processed (or skipped) in the
	// previous generation, and in which neither its own cells nor any neighbouring cell inside its neighbourhood changed,
	// cannot change in this generation; the destination buffer then already holds its cells (they are the same as the source)
	// so nothing is written and its bookkeeping is replayed from a cache
	// skipDirty: 2 * tileRows * tileCols bytes, two maps used alternately by counter parity; each byte has SKIP_PROCESSED set
	// if the tile was processed or skipped in the generation that wrote the map and SKIP_DIRTY set if it or a neighbour changed
	// skipState: SKIP_HEADER words, then SKIP_TILE_WORDS per tile, then SKIP_GROUP_WORDS per 16 tile group
	// header: [0] expected counter, [1] [2] [3] rule identity, [4] width, [5] height, [6] kernel, [7] rule identity
	// any change to the grid made outside the iterator must set skipState[0] = 0xffffffff (or mark the affected tiles dirty)
	const uint32_t numTiles = tileRows * tileCols;
	const uint8_t *const skipCur = skipDirty + (counter & 1) * numTiles;
	uint8_t *const skipNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	uint32_t *const groupCache = tileCache + SKIP_TILE_WORDS * numTiles;

	if (skipState[0] != counter || skipState[1] != (uint32_t)lookup || skipState[2] != 0 || skipState[3] != 0
		|| skipState[4] != width || skipState[5] != height || skipState[6] != 16 || skipState[7] != 0) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		memset((uint8_t *)skipCur, SKIP_DIRTY, numTiles);
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		skipState[1] = (uint32_t)lookup;
		skipState[2] = 0;
		skipState[3] = 0;
		skipState[4] = width;
		skipState[5] = height;
		skipState[6] = 16;
		skipState[7] = 0;
	}
	memset(skipNext, 0, numTiles);

	// lane i of a 16 tile group is tile bit 15 - i
	const v128_t laneByteVec = wasm_u8x16_make(1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0);
	const v128_t laneBitVec = wasm_u8x16_make(128, 64, 32, 16, 8, 4, 2, 1, 128, 64, 32, 16, 8, 4, 2, 1);
	const v128_t processedVec = wasm_u8x16_splat(SKIP_PROCESSED);


	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// the group's tiles that were processed or skipped last generation with no change in or around them
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const v128_t tileLaneVec = wasm_v128_any_true(wasm_v128_and(wasm_i8x16_swizzle(wasm_i16x8_splat(tiles), laneByteVec), laneBitVec)) ?
				wasm_i8x16_ne(wasm_v128_and(wasm_i8x16_swizzle(wasm_i16x8_splat(tiles), laneByteVec), laneBitVec), zeroVec) : zeroVec;
			const uint32_t groupClean = wasm_i8x16_all_true(wasm_v128_or(wasm_i8x16_eq(wasm_v128_load(skipCur + groupTile), processedVec), wasm_v128_not(tileLaneVec)));

			// group cache: [0] valid, [1] tiles, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const groupEntry = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;

			// check if any are occupied
			if (tiles && groupClean && groupEntry[0] && groupEntry[1] == tiles) {
				// no tile in the group can change: replay the group's cached effects
				population += groupEntry[2];
				rowOccupied16[th] |= groupEntry[3];
				for (uint32_t k = 0; k < 8; k++) {
					columnOccupied16[(tw << 4) + 2 * k] |= groupEntry[9 + k] & 0xffff;
					columnOccupied16[(tw << 4) + 2 * k + 1] |= groupEntry[9 + k] >> 16;
				}
				nextTileRow[tw] |= groupEntry[4];
				if (th > 0) {
					belowNextTileRow[tw] |= groupEntry[5];
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= groupEntry[6];
				}
				const uint32_t spill = groupEntry[7];
				if (spill) {
					if (spill & 1) nextTileRow[tw - 1] |= 1;
					if (spill & 2) nextTileRow[tw + 1] |= (1 << 15);
					if (spill & 4) belowNextTileRow[tw - 1] |= 1;
					if (spill & 8) belowNextTileRow[tw + 1] |= (1 << 15);
					if (spill & 16) aboveNextTileRow[tw - 1] |= 1;
					if (spill & 32) aboveNextTileRow[tw + 1] |= (1 << 15);
				}
				diedTiles = groupEntry[8];

				// the group's tiles were skipped this generation
				wasm_v128_store(skipNext + groupTile, wasm_v128_or(wasm_v128_load(skipNext + groupTile), wasm_v128_and(tileLaneVec, processedVec)));

				// next tile columns
				leftX += xSize << 4;
			} else if (tiles) {
				// the group's effects are collected locally, applied at the end and cached
				uint32_t nextTiles = 0;
				uint32_t belowNextTiles = 0;
				uint32_t aboveNextTiles = 0;
				uint32_t groupRow = 0;
				uint32_t groupSpill = 0;
				uint16_t groupCol[16] = {0};
				const uint32_t groupPopBefore = population;

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// tile cache: [0] population, [1] colOccupied | rowOccupied << 16, [2] anyAlive
						const uint32_t skipX = (tw << 4) + (15 - bit);
						const uint32_t skipTile = th * tileCols + skipX;
						uint32_t *const tileEntry = tileCache + SKIP_TILE_WORDS * skipTile;

						if (skipCur[skipTile] == SKIP_PROCESSED) {
							// neither this tile nor its neighbours changed last generation so the tile cannot change, and the
							// destination already holds its cells: replay the cached bookkeeping (there are no births or deaths)
							population += tileEntry[0];
							colOccupied = tileEntry[1] & 0xffff;
							rowOccupied = tileEntry[1] >> 16;
							anyAlive = tileEntry[2];
							skipNext[skipTile] |= SKIP_PROCESSED;
						} else {
							// lanes in which any cell of this tile changed
							v128_t changedVec = zeroVec;
							const uint32_t popBefore = population;

							// process the bottom row of the tile
							uint32_t rowIndex = 32768;

							// whether the cell to the right of the tile is inside the grid
							const uint32_t hasEast = (leftX + 16 < width);

							const uint32_t hasWest = (leftX > 0);

							// process each row of the tile
							const uint8_t *gridRow1 = grid + bottomY * colourGridWidth + leftX;
							uint8_t *nextRow = nextGrid + bottomY * colourGridWidth + leftX;

							// blank row aligned with this tile so the corner cells can be read at the grid edges
							const uint8_t *blankRow = blankColourRow + leftX;

							for (uint32_t y = bottomY; y < topY; y++) {
								// get the rows above and below handling the grid edges
								const uint8_t *gridRow0 = (y > 0) ? gridRow1 - colourGridWidth : blankRow;
								const uint8_t *gridRow2 = (y < height - 1) ? gridRow1 + colourGridWidth : blankRow;

								// get the 16 cells in this row and the rows above and below
								const v128_t origCellsVec = wasm_v128_load(gridRow1);
								const v128_t aboveCellsVec = wasm_v128_load(gridRow0);
								const v128_t belowCellsVec = wasm_v128_load(gridRow2);

								// get the cells either side of the three rows
								const uint32_t westCell = hasWest ? gridRow1[-1] : 0;
								const uint32_t eastCell = hasEast ? gridRow1[16] : 0;
								const uint32_t aboveWestCell = hasWest ? gridRow0[-1] : 0;
								const uint32_t aboveEastCell = hasEast ? gridRow0[16] : 0;
								const uint32_t belowWestCell = hasWest ? gridRow2[-1] : 0;
								const uint32_t belowEastCell = hasEast ? gridRow2[16] : 0;
								const uint32_t edgeCells = westCell | eastCell | aboveWestCell | aboveEastCell | belowWestCell | belowEastCell;

								if (skipEmpty && !(edgeCells || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(aboveCellsVec, origCellsVec), belowCellsVec)))) {
									// every cell's neighbourhood is all zero so every next state is zero
									// there are no births, deaths or population and no occupancy to record
									wasm_v128_store(nextRow, zeroVec);
								} else {
									v128_t newCellsVec;

									// compute the next state for each of the 16 cells
									// (ne is only used to shift into n since the hexagonal neighbourhood has no ne or sw)
									// the loop is fully unrolled with no branches so the 16 independent lookups can overlap
									uint32_t nw = aboveWestCell, n = gridRow0[0];
									uint32_t w = westCell, c = gridRow1[0];
									uint32_t s = gridRow2[0];

									#pragma clang loop unroll(full)
									for (uint32_t i = 0; i < 16; i++) {
										const uint32_t ne = (i < 15) ? gridRow0[i + 1] : aboveEastCell;
										const uint32_t e = (i < 15) ? gridRow1[i + 1] : eastCell;
										const uint32_t se = (i < 15) ? gridRow2[i + 1] : belowEastCell;
										nextRow[i] = lookup[c | (s << 2) | (e << 4) | (w << 6) | (n << 8) | (se << 10) | (nw << 12)];

										// shift neighbourhood left
										nw = n;
										n = ne;
										w = c;
										c = e;
										s = se;
									}

									// load new row
									newCellsVec = wasm_v128_load(nextRow);

									// note which cells in this row changed
									changedVec = wasm_v128_or(changedVec, wasm_i8x16_ne(newCellsVec, origCellsVec));

									// get original alive cells
									v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
									uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

									// get new alive cells
									v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
									uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

									// update births and deaths
									births += __builtin_popcount(newAlive & ~origAlive);
									deaths += __builtin_popcount(origAlive & ~newAlive);

									// get new alive cells in correct order
									newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
									newAlive = wasm_i8x16_bitmask(newAliveVec);

									// update population
									population += __builtin_popcount(newAlive);

									// check if any cell was alive in the source
									anyAlive |= origAlive;

									if (newAlive) {
										colOccupied |= newAlive;
										rowOccupied |= rowIndex;
									}
								}

								// next row
								rowIndex >>= 1;
								gridRow1 += colourGridWidth;
								nextRow += colourGridWidth;
							}

							// save the bookkeeping for when the tile is skipped
							tileEntry[0] = population - popBefore;
							tileEntry[1] = colOccupied | (rowOccupied << 16);
							tileEntry[2] = anyAlive;

							const uint32_t changed = wasm_i8x16_bitmask(changedVec);
							if (changed) {
								// which cells in the first and last rows changed
								const uint32_t tileOffset = bottomY * colourGridWidth + leftX;
								const uint32_t lastOffset = tileOffset + (ySize - 1) * colourGridWidth;
								const uint32_t firstRowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nextGrid + tileOffset), wasm_v128_load(grid + tileOffset)));
								const uint32_t lastRowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nextGrid + lastOffset), wasm_v128_load(grid + lastOffset)));

								// mark this tile, and each neighbouring tile whose neighbourhood includes a changed cell, to be processed
								// next generation
								skipNext[skipTile] |= SKIP_PROCESSED | SKIP_DIRTY;
								const uint32_t hasLeft = (skipX > 0), hasRight = (skipX < tileCols - 1);
								const uint32_t hasBelow = (th > 0), hasAbove = (th < tileRows - 1);
								if ((changed & 1) && hasLeft) skipNext[skipTile - 1] |= SKIP_DIRTY;
								if ((changed & 0x8000) && hasRight) skipNext[skipTile + 1] |= SKIP_DIRTY;
								if (firstRowChg && hasBelow) skipNext[skipTile - tileCols] |= SKIP_DIRTY;
								if (lastRowChg && hasAbove) skipNext[skipTile + tileCols] |= SKIP_DIRTY;
								// hexagonal: a cell's neighbourhood includes the cells at (x - 1, y - 1) and (x + 1, y + 1) but not the other
								// two diagonals, so the bottom left corner affects the tile below left and the top right corner the tile above right
								if ((firstRowChg & 1) && hasBelow && hasLeft) skipNext[skipTile - tileCols - 1] |= SKIP_DIRTY;
								if ((lastRowChg & 0x8000) && hasAbove && hasRight) skipNext[skipTile + tileCols + 1] |= SKIP_DIRTY;
							} else {
								skipNext[skipTile] |= SKIP_PROCESSED;
							}
						}

						// update the column and row occupied cells
						groupCol[15 - bit] = colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						groupRow |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}

				// apply the occupancy and the tiles set in the neighbouring groups
				rowOccupied16[th] |= groupRow;
				for (uint32_t k = 0; k < 16; k++) {
					columnOccupied16[(tw << 4) + k] |= groupCol[k];
				}
				if (groupSpill) {
					if (groupSpill & 1) nextTileRow[tw - 1] |= 1;
					if (groupSpill & 2) nextTileRow[tw + 1] |= (1 << 15);
					if (groupSpill & 4) belowNextTileRow[tw - 1] |= 1;
					if (groupSpill & 8) belowNextTileRow[tw + 1] |= (1 << 15);
					if (groupSpill & 16) aboveNextTileRow[tw - 1] |= 1;
					if (groupSpill & 32) aboveNextTileRow[tw + 1] |= (1 << 15);
				}

				// cache the group's effects for when every tile in it is skipped
				groupEntry[0] = 1;
				groupEntry[1] = tiles;
				groupEntry[2] = population - groupPopBefore;
				groupEntry[3] = groupRow;
				groupEntry[4] = nextTiles;
				groupEntry[5] = belowNextTiles;
				groupEntry[6] = aboveNextTiles;
				groupEntry[7] = groupSpill;
				groupEntry[8] = diedTiles;
				for (uint32_t k = 0; k < 8; k++) {
					groupEntry[9 + k] = groupCol[2 * k] | ((uint32_t)groupCol[2 * k + 1] << 16);
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// the next call continues from this generation
	skipState[0] = counter + 1;

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}


EMSCRIPTEN_KEEPALIVE
// compute RuleLoader rule next generation for hexagonal neighbourhood using 3 bit lookup
void nextGenerationRuleLoaderHexLookup3(
	uint8_t *const colourGrid,
	uint8_t *const nextColourGrid,
	const uint32_t colourGridWidth,
	uint16_t *const tileGrid16,
	uint16_t *const nextTileGrid16,
	uint16_t *const colourTileHistoryGrid,
	const uint32_t tileGridWidth,
	const uint32_t tileGridSize,
	uint16_t *const diedGrid,
	uint16_t *const columnOccupied16,
	const uint32_t columnOccupiedWidth,
	uint16_t *const rowOccupied16,
	const uint32_t rowOccupiedWidth,
	uint8_t *const lookup,
	const uint32_t width,
	const uint32_t height,
	const uint32_t ySize,
	const uint32_t tileRows,
	const uint32_t tileCols,
	uint16_t *const blankTileRow,
	const uint32_t blankTileRowWidth,
	uint8_t *const blankColourRow,
	const uint32_t counter,
	const uint32_t bottomRightSet,
	const uint32_t bottomSet,
	const uint32_t topRightSet,
	const uint32_t topSet,
	const uint32_t bottomLeftSet,
	const uint32_t topLeftSet,
	const uint32_t leftSet,
	const uint32_t rightSet,
	uint32_t *shared,
	uint8_t *const skipDirty,
	uint32_t *const skipState
) {
	// population statistics
	uint32_t population = 0, births = 0, deaths = 0;

	// tile width
	const uint32_t xSize = ySize;

	// tile columns in 16 bit values
	const uint32_t tileCols16 = tileCols >> 4;

	// constants
	const v128_t zeroVec = wasm_u8x16_splat(0);
	const v128_t reverseVec = wasm_u8x16_make(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);

	// next state of a cell whose hexagonal neighbourhood is entirely state 0
	// if this is 0 then any 16 cell row segment with no non-zero cells in or around it can be skipped
	const uint32_t zeroState = lookup[0];
	const uint32_t skipEmpty = (zeroState == 0);

	// change-driven tile skip
	// a cell's next state depends only on its hexagonal neighbourhood, so a tile that was processed (or skipped) in the
	// previous generation, and in which neither its own cells nor any neighbouring cell inside its neighbourhood changed,
	// cannot change in this generation; the destination buffer then already holds its cells (they are the same as the source)
	// so nothing is written and its bookkeeping is replayed from a cache
	// skipDirty: 2 * tileRows * tileCols bytes, two maps used alternately by counter parity; each byte has SKIP_PROCESSED set
	// if the tile was processed or skipped in the generation that wrote the map and SKIP_DIRTY set if it or a neighbour changed
	// skipState: SKIP_HEADER words, then SKIP_TILE_WORDS per tile, then SKIP_GROUP_WORDS per 16 tile group
	// header: [0] expected counter, [1] [2] [3] rule identity, [4] width, [5] height, [6] kernel, [7] rule identity
	// any change to the grid made outside the iterator must set skipState[0] = 0xffffffff (or mark the affected tiles dirty)
	const uint32_t numTiles = tileRows * tileCols;
	const uint8_t *const skipCur = skipDirty + (counter & 1) * numTiles;
	uint8_t *const skipNext = skipDirty + ((counter & 1) ^ 1) * numTiles;
	uint32_t *const tileCache = skipState + SKIP_HEADER;
	uint32_t *const groupCache = tileCache + SKIP_TILE_WORDS * numTiles;

	if (skipState[0] != counter || skipState[1] != (uint32_t)lookup || skipState[2] != 0 || skipState[3] != 0
		|| skipState[4] != width || skipState[5] != height || skipState[6] != 17 || skipState[7] != 0) {
		// not the generation after the last one processed, or the rule, iterator or grid changed: process every tile
		memset((uint8_t *)skipCur, SKIP_DIRTY, numTiles);
		memset(groupCache, 0, tileGridSize * SKIP_GROUP_WORDS * sizeof(*groupCache));
		skipState[1] = (uint32_t)lookup;
		skipState[2] = 0;
		skipState[3] = 0;
		skipState[4] = width;
		skipState[5] = height;
		skipState[6] = 17;
		skipState[7] = 0;
	}
	memset(skipNext, 0, numTiles);

	// lane i of a 16 tile group is tile bit 15 - i
	const v128_t laneByteVec = wasm_u8x16_make(1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0);
	const v128_t laneBitVec = wasm_u8x16_make(128, 64, 32, 16, 8, 4, 2, 1, 128, 64, 32, 16, 8, 4, 2, 1);
	const v128_t processedVec = wasm_u8x16_splat(SKIP_PROCESSED);


	// grid
	uint8_t *grid = nextColourGrid;
	uint8_t *nextGrid = colourGrid;
	uint16_t *tileGrid = nextTileGrid16;
	uint16_t *nextTileGrid = tileGrid16;

	// select the correct grid
	if ((counter & 1) == 0) {
		grid = colourGrid;
		nextGrid = nextColourGrid;
		tileGrid = tileGrid16;
		nextTileGrid = nextTileGrid16;
	}

	// clear column occupied flags
	memset(columnOccupied16, 0, columnOccupiedWidth * sizeof(*columnOccupied16));

	// clear row occupied flags
	memset(rowOccupied16, 0, rowOccupiedWidth * sizeof(*rowOccupied16));

	// clear the next tile grid
	memset(nextTileGrid, 0, tileGridSize * sizeof(*nextTileGrid));

	// set the initial tile row
	uint32_t bottomY = 0;
	uint32_t topY = bottomY + ySize;

	// scan each row of tiles
	for (uint32_t th = 0; th < tileRows; th++) {
		// set initial tile column
		uint32_t leftX = 0;

		// get the colour tile rows
		uint16_t *tileRow = tileGrid + th * tileGridWidth;
		uint16_t *nextTileRow = nextTileGrid + th * tileGridWidth;
		uint16_t *diedRow = diedGrid + th * tileGridWidth;
		uint16_t *belowNextTileRow = blankTileRow;
		uint16_t *aboveNextTileRow = blankTileRow;

		// get the tile row below
		if (th > 0) {
			belowNextTileRow = nextTileRow - tileGridWidth;
		}

		// get the tile row above
		if (th < tileRows - 1) {
			aboveNextTileRow = nextTileRow + tileGridWidth;
		}

		// scan each set of tiles
		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get the next tile group (16 tiles)
			uint32_t tiles = *(tileRow + tw);
			uint32_t diedTiles = 0;

			// the group's tiles that were processed or skipped last generation with no change in or around them
			const uint32_t groupTile = th * tileCols + (tw << 4);
			const v128_t tileLaneVec = wasm_v128_any_true(wasm_v128_and(wasm_i8x16_swizzle(wasm_i16x8_splat(tiles), laneByteVec), laneBitVec)) ?
				wasm_i8x16_ne(wasm_v128_and(wasm_i8x16_swizzle(wasm_i16x8_splat(tiles), laneByteVec), laneBitVec), zeroVec) : zeroVec;
			const uint32_t groupClean = wasm_i8x16_all_true(wasm_v128_or(wasm_i8x16_eq(wasm_v128_load(skipCur + groupTile), processedVec), wasm_v128_not(tileLaneVec)));

			// group cache: [0] valid, [1] tiles, [2] population, [3] rowOccupied, [4] nextTiles, [5] belowNextTiles,
			// [6] aboveNextTiles, [7] spill flags, [8] diedTiles, [9..16] columnOccupied pairs (16 x 16 bits)
			uint32_t *const groupEntry = groupCache + (th * tileGridWidth + tw) * SKIP_GROUP_WORDS;

			// check if any are occupied
			if (tiles && groupClean && groupEntry[0] && groupEntry[1] == tiles) {
				// no tile in the group can change: replay the group's cached effects
				population += groupEntry[2];
				rowOccupied16[th] |= groupEntry[3];
				for (uint32_t k = 0; k < 8; k++) {
					columnOccupied16[(tw << 4) + 2 * k] |= groupEntry[9 + k] & 0xffff;
					columnOccupied16[(tw << 4) + 2 * k + 1] |= groupEntry[9 + k] >> 16;
				}
				nextTileRow[tw] |= groupEntry[4];
				if (th > 0) {
					belowNextTileRow[tw] |= groupEntry[5];
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= groupEntry[6];
				}
				const uint32_t spill = groupEntry[7];
				if (spill) {
					if (spill & 1) nextTileRow[tw - 1] |= 1;
					if (spill & 2) nextTileRow[tw + 1] |= (1 << 15);
					if (spill & 4) belowNextTileRow[tw - 1] |= 1;
					if (spill & 8) belowNextTileRow[tw + 1] |= (1 << 15);
					if (spill & 16) aboveNextTileRow[tw - 1] |= 1;
					if (spill & 32) aboveNextTileRow[tw + 1] |= (1 << 15);
				}
				diedTiles = groupEntry[8];

				// the group's tiles were skipped this generation
				wasm_v128_store(skipNext + groupTile, wasm_v128_or(wasm_v128_load(skipNext + groupTile), wasm_v128_and(tileLaneVec, processedVec)));

				// next tile columns
				leftX += xSize << 4;
			} else if (tiles) {
				// the group's effects are collected locally, applied at the end and cached
				uint32_t nextTiles = 0;
				uint32_t belowNextTiles = 0;
				uint32_t aboveNextTiles = 0;
				uint32_t groupRow = 0;
				uint32_t groupSpill = 0;
				uint16_t groupCol[16] = {0};
				const uint32_t groupPopBefore = population;

				// compute next colour for each tile in the set
				for (int32_t bit = 15; bit >= 0; bit--) {
					// check if this tile is occupied
					if (tiles & (1 << bit)) {
						// mark no cells alive in the source tile
						uint32_t anyAlive = 0;

						// mark no cells in this column
						uint32_t colOccupied = 0;

						// mark no cells in the tile rows
						uint32_t rowOccupied = 0;

						// clear the edge flags
						uint32_t neighbours = 0;

						// tile cache: [0] population, [1] colOccupied | rowOccupied << 16, [2] anyAlive
						const uint32_t skipX = (tw << 4) + (15 - bit);
						const uint32_t skipTile = th * tileCols + skipX;
						uint32_t *const tileEntry = tileCache + SKIP_TILE_WORDS * skipTile;

						if (skipCur[skipTile] == SKIP_PROCESSED) {
							// neither this tile nor its neighbours changed last generation so the tile cannot change, and the
							// destination already holds its cells: replay the cached bookkeeping (there are no births or deaths)
							population += tileEntry[0];
							colOccupied = tileEntry[1] & 0xffff;
							rowOccupied = tileEntry[1] >> 16;
							anyAlive = tileEntry[2];
							skipNext[skipTile] |= SKIP_PROCESSED;
						} else {
							// lanes in which any cell of this tile changed
							v128_t changedVec = zeroVec;
							const uint32_t popBefore = population;

							// process the bottom row of the tile
							uint32_t rowIndex = 32768;

							// whether the cell to the right of the tile is inside the grid
							const uint32_t hasEast = (leftX + 16 < width);

							const uint32_t hasWest = (leftX > 0);

							// process each row of the tile
							const uint8_t *gridRow1 = grid + bottomY * colourGridWidth + leftX;
							uint8_t *nextRow = nextGrid + bottomY * colourGridWidth + leftX;

							// blank row aligned with this tile so the corner cells can be read at the grid edges
							const uint8_t *blankRow = blankColourRow + leftX;

							for (uint32_t y = bottomY; y < topY; y++) {
								// get the rows above and below handling the grid edges
								const uint8_t *gridRow0 = (y > 0) ? gridRow1 - colourGridWidth : blankRow;
								const uint8_t *gridRow2 = (y < height - 1) ? gridRow1 + colourGridWidth : blankRow;

								// get the 16 cells in this row and the rows above and below
								const v128_t origCellsVec = wasm_v128_load(gridRow1);
								const v128_t aboveCellsVec = wasm_v128_load(gridRow0);
								const v128_t belowCellsVec = wasm_v128_load(gridRow2);

								// get the cells either side of the three rows
								const uint32_t westCell = hasWest ? gridRow1[-1] : 0;
								const uint32_t eastCell = hasEast ? gridRow1[16] : 0;
								const uint32_t aboveWestCell = hasWest ? gridRow0[-1] : 0;
								const uint32_t aboveEastCell = hasEast ? gridRow0[16] : 0;
								const uint32_t belowWestCell = hasWest ? gridRow2[-1] : 0;
								const uint32_t belowEastCell = hasEast ? gridRow2[16] : 0;
								const uint32_t edgeCells = westCell | eastCell | aboveWestCell | aboveEastCell | belowWestCell | belowEastCell;

								if (skipEmpty && !(edgeCells || wasm_v128_any_true(wasm_v128_or(wasm_v128_or(aboveCellsVec, origCellsVec), belowCellsVec)))) {
									// every cell's neighbourhood is all zero so every next state is zero
									// there are no births, deaths or population and no occupancy to record
									wasm_v128_store(nextRow, zeroVec);
								} else {
									v128_t newCellsVec;

									// compute the next state for each of the 16 cells
									// (ne is only used to shift into n since the hexagonal neighbourhood has no ne or sw)
									// the loop is fully unrolled with no branches so the 16 independent lookups can overlap
									uint32_t nw = aboveWestCell, n = gridRow0[0];
									uint32_t w = westCell, c = gridRow1[0];
									uint32_t s = gridRow2[0];

									#pragma clang loop unroll(full)
									for (uint32_t i = 0; i < 16; i++) {
										const uint32_t ne = (i < 15) ? gridRow0[i + 1] : aboveEastCell;
										const uint32_t e = (i < 15) ? gridRow1[i + 1] : eastCell;
										const uint32_t se = (i < 15) ? gridRow2[i + 1] : belowEastCell;
										nextRow[i] = lookup[c | (s << 3) | (e << 6) | (w << 9) | (n << 12) | (se << 15) | (nw << 18)];

										// shift neighbourhood left
										nw = n;
										n = ne;
										w = c;
										c = e;
										s = se;
									}

									// load new row
									newCellsVec = wasm_v128_load(nextRow);

									// note which cells in this row changed
									changedVec = wasm_v128_or(changedVec, wasm_i8x16_ne(newCellsVec, origCellsVec));

									// get original alive cells
									v128_t origAliveVec = wasm_u8x16_gt(origCellsVec, zeroVec);
									uint32_t origAlive = wasm_i8x16_bitmask(origAliveVec);

									// get new alive cells
									v128_t newAliveVec = wasm_u8x16_gt(newCellsVec, zeroVec);
									uint32_t newAlive = wasm_i8x16_bitmask(newAliveVec);

									// update births and deaths
									births += __builtin_popcount(newAlive & ~origAlive);
									deaths += __builtin_popcount(origAlive & ~newAlive);

									// get new alive cells in correct order
									newAliveVec = wasm_i8x16_swizzle(newAliveVec, reverseVec);
									newAlive = wasm_i8x16_bitmask(newAliveVec);

									// update population
									population += __builtin_popcount(newAlive);

									// check if any cell was alive in the source
									anyAlive |= origAlive;

									if (newAlive) {
										colOccupied |= newAlive;
										rowOccupied |= rowIndex;
									}
								}

								// next row
								rowIndex >>= 1;
								gridRow1 += colourGridWidth;
								nextRow += colourGridWidth;
							}

							// save the bookkeeping for when the tile is skipped
							tileEntry[0] = population - popBefore;
							tileEntry[1] = colOccupied | (rowOccupied << 16);
							tileEntry[2] = anyAlive;

							const uint32_t changed = wasm_i8x16_bitmask(changedVec);
							if (changed) {
								// which cells in the first and last rows changed
								const uint32_t tileOffset = bottomY * colourGridWidth + leftX;
								const uint32_t lastOffset = tileOffset + (ySize - 1) * colourGridWidth;
								const uint32_t firstRowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nextGrid + tileOffset), wasm_v128_load(grid + tileOffset)));
								const uint32_t lastRowChg = wasm_i8x16_bitmask(wasm_i8x16_ne(wasm_v128_load(nextGrid + lastOffset), wasm_v128_load(grid + lastOffset)));

								// mark this tile, and each neighbouring tile whose neighbourhood includes a changed cell, to be processed
								// next generation
								skipNext[skipTile] |= SKIP_PROCESSED | SKIP_DIRTY;
								const uint32_t hasLeft = (skipX > 0), hasRight = (skipX < tileCols - 1);
								const uint32_t hasBelow = (th > 0), hasAbove = (th < tileRows - 1);
								if ((changed & 1) && hasLeft) skipNext[skipTile - 1] |= SKIP_DIRTY;
								if ((changed & 0x8000) && hasRight) skipNext[skipTile + 1] |= SKIP_DIRTY;
								if (firstRowChg && hasBelow) skipNext[skipTile - tileCols] |= SKIP_DIRTY;
								if (lastRowChg && hasAbove) skipNext[skipTile + tileCols] |= SKIP_DIRTY;
								// hexagonal: a cell's neighbourhood includes the cells at (x - 1, y - 1) and (x + 1, y + 1) but not the other
								// two diagonals, so the bottom left corner affects the tile below left and the top right corner the tile above right
								if ((firstRowChg & 1) && hasBelow && hasLeft) skipNext[skipTile - tileCols - 1] |= SKIP_DIRTY;
								if ((lastRowChg & 0x8000) && hasAbove && hasRight) skipNext[skipTile + tileCols + 1] |= SKIP_DIRTY;
							} else {
								skipNext[skipTile] |= SKIP_PROCESSED;
							}
						}

						// update the column and row occupied cells
						groupCol[15 - bit] = colOccupied;

						// update tile grid if any cells are set
						if (colOccupied) {
							// set this tile
							nextTiles |= (1 << bit);

							// check for neighbours
							if (rowOccupied & 1) {
								neighbours |= topSet;
								if (colOccupied & 32768) {
									neighbours |= topLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= topRightSet;
								}
							}

							if (rowOccupied & 32768) {
								neighbours |= bottomSet;
								if (colOccupied & 32768) {
									neighbours |= bottomLeftSet;
								}
								if (colOccupied & 1) {
									neighbours |= bottomRightSet;
								}
							}

							if (colOccupied & 32768) {
								neighbours |= leftSet;
							}

							if (colOccupied & 1) {
								neighbours |= rightSet;
							}

							// update any neighbouring tiles
							if (neighbours) {
								// check whether left edge occupied
								if (neighbours & leftSet) {
									if (bit < 15) {
										nextTiles |= (1 << (bit + 1));
									} else {
										// set in previous set if not at left edge
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 1;
										}
									}
								}

								// check whether right edge occupied
								if (neighbours & rightSet) {
									if (bit > 0) {
										nextTiles |= (1 << (bit - 1));
									} else {
										// set carry over to go into next set if not at right edge
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 2;
										}
									}
								}

								// check whether bottom edge occupied
								if (neighbours & bottomSet) {
									// set in lower tile set
									belowNextTiles |= (1 << bit);
								}

								// check whether top edge occupied
								if (neighbours & topSet) {
									// set in upper tile set
									aboveNextTiles |= (1 << bit);
								}

								// check whether bottom left occupied
								if (neighbours & bottomLeftSet) {
									if (bit < 15) {
										belowNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 4;
										}
									}
								}

								// check whether bottom right occupied
								if (neighbours & bottomRightSet) {
									if (bit > 0) {
										belowNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 8;
										}
									}
								}

								// check whether top left occupied
								if (neighbours & topLeftSet) {
									if (bit < 15) {
										aboveNextTiles |= (1 << (bit + 1));
									} else {
										if ((tw > 0) && (leftX > 0)) {
											groupSpill |= 16;
										}
									}
								}

								// check whether top right occupied
								if (neighbours & topRightSet) {
									if (bit > 0) {
										aboveNextTiles |= (1 << (bit - 1));
									} else {
										if ((tw < tileCols16 - 1) && (leftX < width - 1)) {
											groupSpill |= 32;
										}
									}
								}
							}
						} else {
							// all the cells in the tile died so check if any source cells were alive
							if (anyAlive) {
								diedTiles |= 1 << bit;
							}
						}

						// save the row occupied falgs
						groupRow |= rowOccupied;
					}

					// next tile columns
					leftX += xSize;
				}

				// save the tile groups
				nextTileRow[tw] |= nextTiles;
				if (th > 0) {
					belowNextTileRow[tw] |= belowNextTiles;
				}
				if (th < tileRows - 1) {
					aboveNextTileRow[tw] |= aboveNextTiles;
				}

				// apply the occupancy and the tiles set in the neighbouring groups
				rowOccupied16[th] |= groupRow;
				for (uint32_t k = 0; k < 16; k++) {
					columnOccupied16[(tw << 4) + k] |= groupCol[k];
				}
				if (groupSpill) {
					if (groupSpill & 1) nextTileRow[tw - 1] |= 1;
					if (groupSpill & 2) nextTileRow[tw + 1] |= (1 << 15);
					if (groupSpill & 4) belowNextTileRow[tw - 1] |= 1;
					if (groupSpill & 8) belowNextTileRow[tw + 1] |= (1 << 15);
					if (groupSpill & 16) aboveNextTileRow[tw - 1] |= 1;
					if (groupSpill & 32) aboveNextTileRow[tw + 1] |= (1 << 15);
				}

				// cache the group's effects for when every tile in it is skipped
				groupEntry[0] = 1;
				groupEntry[1] = tiles;
				groupEntry[2] = population - groupPopBefore;
				groupEntry[3] = groupRow;
				groupEntry[4] = nextTiles;
				groupEntry[5] = belowNextTiles;
				groupEntry[6] = aboveNextTiles;
				groupEntry[7] = groupSpill;
				groupEntry[8] = diedTiles;
				for (uint32_t k = 0; k < 8; k++) {
					groupEntry[9 + k] = groupCol[2 * k] | ((uint32_t)groupCol[2 * k + 1] << 16);
				}
			} else {
				// skip tile set
				leftX += xSize << 4;
			}

			// update tiles where all cells died
			diedRow[tw] = diedTiles;
		}

		// next tile rows
		bottomY += ySize;
		topY += ySize;
	}

	// clear the blank tile row since it may have been written to at top and bottom
	memset(blankTileRow, 0, blankTileRowWidth * sizeof(*blankTileRow));

	// clear tiles in source that died
	clearTilesThatDied(grid, colourGridWidth, diedGrid, tileRows, tileGridWidth, xSize, ySize, tileCols16);

	// set the history tile grid to the colour tile grid
	for (uint32_t y = 0; y < tileGridSize; y++) {
		colourTileHistoryGrid[y] |= tileGrid[y] | nextTileGrid[y];
	}

	// the next call continues from this generation
	skipState[0] = counter + 1;

	// return data to JS
	*shared++ = population;
	*shared++ = births;
	*shared++ = deaths;

	// update bounding box
	shared = updateBoundingBox(columnOccupied16, columnOccupiedWidth, rowOccupied16, rowOccupiedWidth, width, height, shared);
}
