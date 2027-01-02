// LifeViewer WebAssembly functions
// Faster versions of LifeViewer functions implemented using WebAssembly SIMD Intrinstics
// See: https://emscripten.org/docs/porting/simd.html#webassembly-simd-intrinsics
//
// Rendering
//	createNxNColourGrid (N = 2, 4, 8, 16, 32)
//	createNxNColourGridSuper (N = 2, 4, 8, 16, 32)
//	renderGridNoClipNoRotate (single layer, square or triangular)
//	renderGridClipNoRotate (single layer, square or triangular)
//	renderOverlayNoClipNoRotate (single layer [R]History)
//	renderOverlayClipNoRotate (single layer [R]History)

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
#include <math.h>


EMSCRIPTEN_KEEPALIVE
// create the 2x2 colour grid by finding the maximum pixel value in each 2x2 block
void create2x2ColourGrid(
	uint32_t *const colourGrid,
	uint32_t *const smallColourGrid,
	uint16_t *const tileGrid,
	const uint32_t tileX,
	const uint32_t tileRows,
	const uint32_t tileCols,
	const uint32_t colourGridWidth
) {
	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;
	const uint32_t tileGridWidth = colourGridWidth >> 6;
	const uint32_t xSize4 = xSize << 4;

	// swizzle for column pairs
	const v128_t swizzle1 = wasm_u8x16_make(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);

	// row offsets
	const uint32_t cgw2 = colourGridWidth + colourGridWidth;
	const uint32_t cgw3 = cgw2 + colourGridWidth;
	const uint32_t cgw4 = cgw3 + colourGridWidth;
	const uint32_t cgw5 = cgw4 + colourGridWidth;
	const uint32_t cgw6 = cgw5 + colourGridWidth;
	const uint32_t cgw7 = cgw6 + colourGridWidth;
	const uint32_t cgw8 = cgw7 + colourGridWidth;

	// find each occupied tile
	uint32_t tileRowOffset = 0;

	for (uint32_t th = 0; th < tileRows; th++) {
		uint32_t leftX = 0;
		const uint32_t colourRowOffset = (th << 4) * colourGridWidth;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			uint16_t tiles = tileGrid[tw + tileRowOffset];

			if (tiles) {
				for (int32_t b = 15; b >= 0; b--) {
					if (tiles & (1 << b)) {
						const uint32_t cr = leftX << 2;
						uint32_t *colourRow = colourGrid + cr + colourRowOffset;
						uint32_t *smallRow = smallColourGrid + cr + colourRowOffset;

						// load rows 1 to 8
						v128_t row1 = wasm_v128_load(colourRow);
						v128_t row2 = wasm_v128_load(colourRow + colourGridWidth);
						v128_t row3 = wasm_v128_load(colourRow + cgw2);
						v128_t row4 = wasm_v128_load(colourRow + cgw3);
						v128_t row5 = wasm_v128_load(colourRow + cgw4);
						v128_t row6 = wasm_v128_load(colourRow + cgw5);
						v128_t row7 = wasm_v128_load(colourRow + cgw6);
						v128_t row8 = wasm_v128_load(colourRow + cgw7);

						// create the maximum of each row pair
						row1 = wasm_u8x16_max(row1, row2);
						row3 = wasm_u8x16_max(row3, row4);
						row5 = wasm_u8x16_max(row5, row6);
						row7 = wasm_u8x16_max(row7, row8);

						// create the maximum of each coloumn pair
						row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle1));
						row3 = wasm_u8x16_max(row3, wasm_i8x16_swizzle(row3, swizzle1));
						row5 = wasm_u8x16_max(row5, wasm_i8x16_swizzle(row5, swizzle1));
						row7 = wasm_u8x16_max(row7, wasm_i8x16_swizzle(row7, swizzle1));

						// write to the small grid
						wasm_v128_store(smallRow, row1);
						wasm_v128_store(smallRow + cgw2, row3);
						wasm_v128_store(smallRow + cgw4, row5);
						wasm_v128_store(smallRow + cgw6, row7);

						// go to next 8 rows
						colourRow += cgw8;
						smallRow += cgw8;

						// load rows 9 to 16
						row1 = wasm_v128_load(colourRow);
						row2 = wasm_v128_load(colourRow + colourGridWidth);
						row3 = wasm_v128_load(colourRow + cgw2);
						row4 = wasm_v128_load(colourRow + cgw3);
						row5 = wasm_v128_load(colourRow + cgw4);
						row6 = wasm_v128_load(colourRow + cgw5);
						row7 = wasm_v128_load(colourRow + cgw6);
						row8 = wasm_v128_load(colourRow + cgw7);

						// create the maximum of each row pair
						row1 = wasm_u8x16_max(row1, row2);
						row3 = wasm_u8x16_max(row3, row4);
						row5 = wasm_u8x16_max(row5, row6);
						row7 = wasm_u8x16_max(row7, row8);

						// create the maximum of each coloumn pair
						row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle1));
						row3 = wasm_u8x16_max(row3, wasm_i8x16_swizzle(row3, swizzle1));
						row5 = wasm_u8x16_max(row5, wasm_i8x16_swizzle(row5, swizzle1));
						row7 = wasm_u8x16_max(row7, wasm_i8x16_swizzle(row7, swizzle1));

						// write to the small grid
						wasm_v128_store(smallRow, row1);
						wasm_v128_store(smallRow + cgw2, row3);
						wasm_v128_store(smallRow + cgw4, row5);
						wasm_v128_store(smallRow + cgw6, row7);
					}
					leftX += xSize;
				}
			} else {
				leftX += xSize4;
			}
		}

		tileRowOffset += tileGridWidth;
	}
}


EMSCRIPTEN_KEEPALIVE
// create 4x4 colour grid
void create4x4ColourGrid(
	uint32_t *const colourGrid,
	uint32_t *const smallColourGrid,
	uint16_t *const tileGrid,
	const uint32_t tileY,
	const uint32_t tileX,
	const uint32_t tileRows,
	const uint32_t tileCols,
	const uint32_t colourGridWidth
) {
	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;
	const int32_t tileGridWidth = colourGridWidth >> 6;
	const uint32_t xSize4 = xSize << 4;

	// grid width multiples
	const uint32_t cgw2 = colourGridWidth + colourGridWidth;
	const uint32_t cgw3 = cgw2 + colourGridWidth;
	const uint32_t cgw4 = cgw3 + colourGridWidth;

	// swizzles for column pairs
	const v128_t swizzle2 = wasm_u8x16_make(2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1);
	const v128_t swizzle1 = wasm_u8x16_make(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0);

	// find each occupied tile
	uint32_t tileRowOffset = 0;
	uint32_t bottomY = 0, topY = tileY;

	for (uint32_t th = 0; th < tileRows; th++) {
		uint32_t leftX = 0;
		const uint32_t colourRowOffset = (th << 4) * colourGridWidth;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			uint16_t tiles = tileGrid[tw + tileRowOffset];

			if (tiles) {
				for (int32_t b = 15; b >= 0; b--) {
					if (tiles & (1 << b)) {
						uint32_t cr = leftX << 2;
						uint32_t *colourRow = colourGrid + cr + colourRowOffset;
						uint32_t *smallRow = smallColourGrid + cr + colourRowOffset;

						for (uint32_t h = bottomY; h < topY; h += 4) {
							// load 4 rows
							v128_t row1 = wasm_v128_load(colourRow);
							v128_t row2 = wasm_v128_load(colourRow + colourGridWidth);
							v128_t row3 = wasm_v128_load(colourRow + cgw2);
							v128_t row4 = wasm_v128_load(colourRow + cgw3);

							// create the maximum of each row pair
							row1 = wasm_u8x16_max(row1, row2);
							row3 = wasm_u8x16_max(row3, row4);
							row1 = wasm_u8x16_max(row1, row3);

							// create the maximum of each column pair
							row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle1));

							// create the maximum of each pair of column pairs
							row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle2));

							// write to the small grid
							wasm_v128_store(smallRow, row1);

							// next 4 rows
							colourRow += cgw4;
							smallRow += cgw4;
						}
					}
					leftX += xSize;
				}
			} else {
				leftX += xSize4;
			}
		}

		bottomY += tileY;
		topY += tileY;
		tileRowOffset += tileGridWidth;
	}
}


EMSCRIPTEN_KEEPALIVE
// create 8x8 colour grid
void create8x8ColourGrid(
	uint32_t *const colourGrid,
	uint32_t *const smallColourGrid,
	uint16_t *const tileGrid,
	const uint32_t tileY,
	const uint32_t tileX,
	const uint32_t tileRows,
	const uint32_t tileCols,
	const uint32_t colourGridWidth
) {
	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;
	const uint32_t tileGridWidth = colourGridWidth >> 6;
	const uint32_t xSize4 = xSize << 4;

	// swizzles for column pairs
	const v128_t swizzle4 = wasm_u8x16_make(4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3);
	const v128_t swizzle2 = wasm_u8x16_make(2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1);
	const v128_t swizzle1 = wasm_u8x16_make(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0);

	// row offsets
	const uint32_t cgw2 = colourGridWidth + colourGridWidth;
	const uint32_t cgw3 = cgw2 + colourGridWidth;
	const uint32_t cgw4 = cgw3 + colourGridWidth;
	const uint32_t cgw5 = cgw4 + colourGridWidth;
	const uint32_t cgw6 = cgw5 + colourGridWidth;
	const uint32_t cgw7 = cgw6 + colourGridWidth;
	const uint32_t cgw8 = cgw7 + colourGridWidth;

	// find each occupied tile
	uint32_t tileRowOffset = 0;
	uint32_t bottomY = 0, topY = tileY;

	for (uint32_t th = 0; th < tileRows; th++) {
		uint32_t leftX = 0;
		const uint32_t colourRowOffset = (th << 4) * colourGridWidth;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			uint16_t tiles = tileGrid[tw + tileRowOffset];

			if (tiles) {
				for (int32_t b = 15; b >= 0; b--) {
					if (tiles & (1 << b)) {
						uint32_t cr = leftX << 2;
						uint32_t *colourRow = colourGrid + cr + colourRowOffset;
						uint32_t *smallRow = smallColourGrid + cr + colourRowOffset;

						for (uint32_t h = bottomY; h < topY; h += 8) {
							// load 8 rows
							v128_t row1 = wasm_v128_load(colourRow);
							v128_t row2 = wasm_v128_load(colourRow + colourGridWidth);
							v128_t row3 = wasm_v128_load(colourRow + cgw2);
							v128_t row4 = wasm_v128_load(colourRow + cgw3);
							v128_t row5 = wasm_v128_load(colourRow + cgw4);
							v128_t row6 = wasm_v128_load(colourRow + cgw5);
							v128_t row7 = wasm_v128_load(colourRow + cgw6);
							v128_t row8 = wasm_v128_load(colourRow + cgw7);

							// create the maximum of the rows
							row1 = wasm_u8x16_max(row1, row2);
							row3 = wasm_u8x16_max(row3, row4);
							row5 = wasm_u8x16_max(row5, row6);
							row7 = wasm_u8x16_max(row7, row8);
							row1 = wasm_u8x16_max(row1, row3);
							row5 = wasm_u8x16_max(row5, row7);
							row1 = wasm_u8x16_max(row1, row5);

							// create the maximum of each column pair
							row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle1));

							// create the maximum of each group of 2
							row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle2));

							// create the maximum of each group of 4
							row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle4));

							// write to the small grid
							wasm_v128_store(smallRow, row1);

							colourRow += cgw8;
							smallRow += cgw8;
						}
					}
					leftX += xSize;
				}
			} else {
				leftX += xSize4;
			}
		}

		bottomY += tileY;
		topY += tileY;
		tileRowOffset += tileGridWidth;
	}
}


// create 16x16 colour grid
void create16x16ColourGrid(
	uint32_t *colourGrid,
	uint32_t *smallColourGrid,
	uint16_t *tileGrid,
	const uint32_t tileX,
	const uint32_t tileRows,
	const uint32_t tileCols,
	const uint32_t colourGridWidth
) {
	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;
	const uint32_t tileGridWidth = colourGridWidth >> 6;
	const uint32_t xSize4 = xSize << 4;

	// swizzles for column pairs
	const v128_t swizzle8 = wasm_u8x16_make(8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7);
	const v128_t swizzle4 = wasm_u8x16_make(4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3);
	const v128_t swizzle2 = wasm_u8x16_make(2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1);
	const v128_t swizzle1 = wasm_u8x16_make(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0);

	// row offsets
	const uint32_t cgw2 = colourGridWidth + colourGridWidth;
	const uint32_t cgw3 = cgw2 + colourGridWidth;
	const uint32_t cgw4 = cgw3 + colourGridWidth;
	const uint32_t cgw5 = cgw4 + colourGridWidth;
	const uint32_t cgw6 = cgw5 + colourGridWidth;
	const uint32_t cgw7 = cgw6 + colourGridWidth;
	const uint32_t cgw8 = cgw7 + colourGridWidth;

	// find each occupied tile
	uint32_t tileRowOffset = 0;

	for (uint32_t th = 0; th < tileRows; th++) {
		uint32_t leftX = 0;
		const uint32_t colourRowOffset = (th << 4) * colourGridWidth;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			uint16_t tiles = tileGrid[tw + tileRowOffset];

			if (tiles) {
				for (int32_t b = 15; b >= 0; b--) {
					if (tiles & (1 << b)) {
						uint32_t cr = leftX << 2;
						uint32_t *colourRow = colourGrid + cr + colourRowOffset;
						uint32_t *smallRow = smallColourGrid + cr + colourRowOffset;

						// load first 8 rows
						v128_t row1 = wasm_v128_load(colourRow);
						v128_t row2 = wasm_v128_load(colourRow + colourGridWidth);
						v128_t row3 = wasm_v128_load(colourRow + cgw2);
						v128_t row4 = wasm_v128_load(colourRow + cgw3);
						v128_t row5 = wasm_v128_load(colourRow + cgw4);
						v128_t row6 = wasm_v128_load(colourRow + cgw5);
						v128_t row7 = wasm_v128_load(colourRow + cgw6);
						v128_t row8 = wasm_v128_load(colourRow + cgw7);

						// create the maximum of the rows
						row1 = wasm_u8x16_max(row1, row2);
						row3 = wasm_u8x16_max(row3, row4);
						row5 = wasm_u8x16_max(row5, row6);
						row7 = wasm_u8x16_max(row7, row8);
						row1 = wasm_u8x16_max(row1, row3);
						row5 = wasm_u8x16_max(row5, row7);
						v128_t result1 = wasm_u8x16_max(row1, row5);

						// load next 8 rows
						colourRow += cgw8;
						row1 = wasm_v128_load(colourRow);
						row2 = wasm_v128_load(colourRow + colourGridWidth);
						row3 = wasm_v128_load(colourRow + cgw2);
						row4 = wasm_v128_load(colourRow + cgw3);
						row5 = wasm_v128_load(colourRow + cgw4);
						row6 = wasm_v128_load(colourRow + cgw5);
						row7 = wasm_v128_load(colourRow + cgw6);
						row8 = wasm_v128_load(colourRow + cgw7);

						// create the maximum of the rows
						row1 = wasm_u8x16_max(row1, row2);
						row3 = wasm_u8x16_max(row3, row4);
						row5 = wasm_u8x16_max(row5, row6);
						row7 = wasm_u8x16_max(row7, row8);
						row1 = wasm_u8x16_max(row1, row3);
						row5 = wasm_u8x16_max(row5, row7);
						v128_t result2 = wasm_u8x16_max(row1, row5);

						// create the maximum of the two blocks of 8 rows
						v128_t result = wasm_u8x16_max(result1, result2);

						// create the maximum of each column pair
						result = wasm_u8x16_max(result, wasm_i8x16_swizzle(result, swizzle1));

						// create the maximum of each group of 2
						result = wasm_u8x16_max(result, wasm_i8x16_swizzle(result, swizzle2));

						// create the maximum of each group of 4
						result = wasm_u8x16_max(result, wasm_i8x16_swizzle(result, swizzle4));

						// create the maximum of each group of 8
						result = wasm_u8x16_max(result, wasm_i8x16_swizzle(result, swizzle8));

						// write to the small grid
						wasm_v128_store(smallRow, result);
					}
					leftX += xSize;
				}
			} else {
				leftX += xSize4;
			}
		}

		tileRowOffset += tileGridWidth;
	}
}


EMSCRIPTEN_KEEPALIVE
// create 32x32 colour grid
void create32x32ColourGrid(
	uint32_t *const colourGrid,
	uint32_t *const smallColourGrid,
	uint16_t *const tileGrid,
	const uint32_t tileY,
	const uint32_t tileX,
	const uint32_t tileRows,
	const uint32_t tileCols,
	const uint32_t colourGridWidth
) {
	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;
	const uint32_t tileGridWidth = colourGridWidth >> 6;
	const uint32_t xSize4 = xSize << 4;
	const uint32_t xSize1 = xSize << 1;

	// swizzles for column pairs
	const v128_t swizzle8 = wasm_u8x16_make(8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7);
	const v128_t swizzle4 = wasm_u8x16_make(4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3);
	const v128_t swizzle2 = wasm_u8x16_make(2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1);
	const v128_t swizzle1 = wasm_u8x16_make(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0);

	// row offsets
	const uint32_t cgw2 = colourGridWidth + colourGridWidth;
	const uint32_t cgw3 = cgw2 + colourGridWidth;
	const uint32_t cgw4 = cgw3 + colourGridWidth;

	// find each occupied set of 2x2 tiles
	uint32_t tileRowOffset = 0;
	uint32_t bottomY = 0, topY = tileY << 1;

	for (uint32_t th = 0; th < tileRows; th += 2) {
		uint32_t leftX = 0;
		uint32_t colourRowOffset = (th << 4) * colourGridWidth;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get two sets of tiles
			uint16_t tiles = tileGrid[tw + tileRowOffset] | tileGrid[tw + tileRowOffset + tileGridWidth];

			if (tiles) {
				// check pairs of tiles
				for (int32_t b = (1 << 15 | 1 << 14); b > 0; b >>= 2) {
					if (tiles & b) {
						uint32_t cr = leftX << 2;
						uint32_t *colourRow = colourGrid + cr + colourRowOffset;
						uint32_t *smallRow = smallColourGrid + cr + colourRowOffset;

						// maximum of each byte lane over the whole block, reduced to one value at the end
						v128_t blockMax = wasm_i8x16_splat(0);

						// process the left two tiles
							for (uint32_t h = bottomY; h < topY; h += 4) {
								v128_t row1 = wasm_v128_load(colourRow);
								v128_t row2 = wasm_v128_load(colourRow + colourGridWidth);
								v128_t row3 = wasm_v128_load(colourRow + cgw2);
								v128_t row4 = wasm_v128_load(colourRow + cgw3);
								blockMax = wasm_u8x16_max(blockMax, wasm_u8x16_max(wasm_u8x16_max(row1, row2), wasm_u8x16_max(row3, row4)));
								colourRow += cgw4;
							}

						// process the right two tiles
						colourRow = colourGrid + cr + colourRowOffset + 4;
							for (uint32_t h = bottomY; h < topY; h += 4) {
								v128_t row1 = wasm_v128_load(colourRow);
								v128_t row2 = wasm_v128_load(colourRow + colourGridWidth);
								v128_t row3 = wasm_v128_load(colourRow + cgw2);
								v128_t row4 = wasm_v128_load(colourRow + cgw3);
								blockMax = wasm_u8x16_max(blockMax, wasm_u8x16_max(wasm_u8x16_max(row1, row2), wasm_u8x16_max(row3, row4)));
								colourRow += cgw4;
							}

						// reduce 16 lanes to 1
						blockMax = wasm_u8x16_max(blockMax, wasm_i8x16_swizzle(blockMax, swizzle8));
						blockMax = wasm_u8x16_max(blockMax, wasm_i8x16_swizzle(blockMax, swizzle4));
						blockMax = wasm_u8x16_max(blockMax, wasm_i8x16_swizzle(blockMax, swizzle2));
						blockMax = wasm_u8x16_max(blockMax, wasm_i8x16_swizzle(blockMax, swizzle1));
						const uint32_t max = wasm_u8x16_extract_lane(blockMax, 0);

						*smallRow = max;
					}
					leftX += xSize1;
				}
			} else {
				leftX += xSize4;
			}
		}

		bottomY += tileY << 1;
		topY += tileY << 1;
		tileRowOffset += tileGridWidth << 1;
	}
}


EMSCRIPTEN_KEEPALIVE
// create the 2x2 colour grid by finding the maximum pixel value in each 2x2 block
void create2x2ColourGridSuper(
	uint32_t *const colourGrid,
	uint32_t *const smallColourGrid,
	uint16_t *const tileGrid,
	const uint32_t tileX,
	const uint32_t tileRows,
	const uint32_t tileCols,
	const uint32_t colourGridWidth
) {
	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;
	const uint32_t tileGridWidth = colourGridWidth >> 6;
	const uint32_t xSize4 = xSize << 4;

	// swizzle for column pairs
	const v128_t swizzle1 = wasm_u8x16_make(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);

	// mask for isolating LSB
	const v128_t lsbMask = wasm_u8x16_splat(1);

	// mark for removing shifted LSB
	const v128_t removeMask = wasm_u8x16_splat((1 << 5) - 1);

	// row offsets
	const uint32_t cgw2 = colourGridWidth + colourGridWidth;
	const uint32_t cgw3 = cgw2 + colourGridWidth;
	const uint32_t cgw4 = cgw3 + colourGridWidth;
	const uint32_t cgw5 = cgw4 + colourGridWidth;
	const uint32_t cgw6 = cgw5 + colourGridWidth;
	const uint32_t cgw7 = cgw6 + colourGridWidth;
	const uint32_t cgw8 = cgw7 + colourGridWidth;

	// find each occupied tile
	uint32_t tileRowOffset = 0;

	for (uint32_t th = 0; th < tileRows; th++) {
		uint32_t leftX = 0;
		const uint32_t colourRowOffset = (th << 4) * colourGridWidth;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			uint16_t tiles = tileGrid[tw + tileRowOffset];

			if (tiles) {
				for (int32_t b = 15; b >= 0; b--) {
					if (tiles & (1 << b)) {
						const uint32_t cr = leftX << 2;
						uint32_t *colourRow = colourGrid + cr + colourRowOffset;
						uint32_t *smallRow = smallColourGrid + cr + colourRowOffset;

						// load rows 1 to 8
						v128_t row1 = wasm_v128_load(colourRow);
						row1 = wasm_v128_or(row1, wasm_i8x16_shl(wasm_v128_and(row1, lsbMask), 5));
						v128_t row2 = wasm_v128_load(colourRow + colourGridWidth);
						row2 = wasm_v128_or(row2, wasm_i8x16_shl(wasm_v128_and(row2, lsbMask), 5));
						v128_t row3 = wasm_v128_load(colourRow + cgw2);
						row3 = wasm_v128_or(row3, wasm_i8x16_shl(wasm_v128_and(row3, lsbMask), 5));
						v128_t row4 = wasm_v128_load(colourRow + cgw3);
						row4 = wasm_v128_or(row4, wasm_i8x16_shl(wasm_v128_and(row4, lsbMask), 5));
						v128_t row5 = wasm_v128_load(colourRow + cgw4);
						row5 = wasm_v128_or(row5, wasm_i8x16_shl(wasm_v128_and(row5, lsbMask), 5));
						v128_t row6 = wasm_v128_load(colourRow + cgw5);
						row6 = wasm_v128_or(row6, wasm_i8x16_shl(wasm_v128_and(row6, lsbMask), 5));
						v128_t row7 = wasm_v128_load(colourRow + cgw6);
						row7 = wasm_v128_or(row7, wasm_i8x16_shl(wasm_v128_and(row7, lsbMask), 5));
						v128_t row8 = wasm_v128_load(colourRow + cgw7);
						row8 = wasm_v128_or(row8, wasm_i8x16_shl(wasm_v128_and(row8, lsbMask), 5));

						// create the maximum of each row pair
						row1 = wasm_u8x16_max(row1, row2);
						row3 = wasm_u8x16_max(row3, row4);
						row5 = wasm_u8x16_max(row5, row6);
						row7 = wasm_u8x16_max(row7, row8);

						// create the maximum of each coloumn pair
						row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle1));
						row3 = wasm_u8x16_max(row3, wasm_i8x16_swizzle(row3, swizzle1));
						row5 = wasm_u8x16_max(row5, wasm_i8x16_swizzle(row5, swizzle1));
						row7 = wasm_u8x16_max(row7, wasm_i8x16_swizzle(row7, swizzle1));

						// write to the small grid
						wasm_v128_store(smallRow, wasm_v128_and(row1, removeMask));
						wasm_v128_store(smallRow + cgw2, wasm_v128_and(row3, removeMask));
						wasm_v128_store(smallRow + cgw4, wasm_v128_and(row5, removeMask));
						wasm_v128_store(smallRow + cgw6, wasm_v128_and(row7, removeMask));

						// go to next 8 rows
						colourRow += cgw8;
						smallRow += cgw8;

						// load rows 9 to 16
						row1 = wasm_v128_load(colourRow);
						row1 = wasm_v128_or(row1, wasm_i8x16_shl(wasm_v128_and(row1, lsbMask), 5));
						row2 = wasm_v128_load(colourRow + colourGridWidth);
						row2 = wasm_v128_or(row2, wasm_i8x16_shl(wasm_v128_and(row2, lsbMask), 5));
						row3 = wasm_v128_load(colourRow + cgw2);
						row3 = wasm_v128_or(row3, wasm_i8x16_shl(wasm_v128_and(row3, lsbMask), 5));
						row4 = wasm_v128_load(colourRow + cgw3);
						row4 = wasm_v128_or(row4, wasm_i8x16_shl(wasm_v128_and(row4, lsbMask), 5));
						row5 = wasm_v128_load(colourRow + cgw4);
						row5 = wasm_v128_or(row5, wasm_i8x16_shl(wasm_v128_and(row5, lsbMask), 5));
						row6 = wasm_v128_load(colourRow + cgw5);
						row6 = wasm_v128_or(row6, wasm_i8x16_shl(wasm_v128_and(row6, lsbMask), 5));
						row7 = wasm_v128_load(colourRow + cgw6);
						row7 = wasm_v128_or(row7, wasm_i8x16_shl(wasm_v128_and(row7, lsbMask), 5));
						row8 = wasm_v128_load(colourRow + cgw7);
						row8 = wasm_v128_or(row8, wasm_i8x16_shl(wasm_v128_and(row8, lsbMask), 5));

						// create the maximum of each row pair
						row1 = wasm_u8x16_max(row1, row2);
						row3 = wasm_u8x16_max(row3, row4);
						row5 = wasm_u8x16_max(row5, row6);
						row7 = wasm_u8x16_max(row7, row8);

						// create the maximum of each coloumn pair
						row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle1));
						row3 = wasm_u8x16_max(row3, wasm_i8x16_swizzle(row3, swizzle1));
						row5 = wasm_u8x16_max(row5, wasm_i8x16_swizzle(row5, swizzle1));
						row7 = wasm_u8x16_max(row7, wasm_i8x16_swizzle(row7, swizzle1));

						// write to the small grid
						wasm_v128_store(smallRow, wasm_v128_and(row1, removeMask));
						wasm_v128_store(smallRow + cgw2, wasm_v128_and(row3, removeMask));
						wasm_v128_store(smallRow + cgw4, wasm_v128_and(row5, removeMask));
						wasm_v128_store(smallRow + cgw6, wasm_v128_and(row7, removeMask));
					}
					leftX += xSize;
				}
			} else {
				leftX += xSize4;
			}
		}

		tileRowOffset += tileGridWidth;
	}
}


EMSCRIPTEN_KEEPALIVE
// create 4x4 colour grid
void create4x4ColourGridSuper(
	uint32_t *const colourGrid,
	uint32_t *const smallColourGrid,
	uint16_t *const tileGrid,
	const uint32_t tileY,
	const uint32_t tileX,
	const uint32_t tileRows,
	const uint32_t tileCols,
	const uint32_t colourGridWidth
) {
	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;
	const int32_t tileGridWidth = colourGridWidth >> 6;
	const uint32_t xSize4 = xSize << 4;

	// grid width multiples
	const uint32_t cgw2 = colourGridWidth + colourGridWidth;
	const uint32_t cgw3 = cgw2 + colourGridWidth;
	const uint32_t cgw4 = cgw3 + colourGridWidth;

	// swizzles for column pairs
	const v128_t swizzle2 = wasm_u8x16_make(2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1);
	const v128_t swizzle1 = wasm_u8x16_make(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0);

	// mask for isolating LSB
	const v128_t lsbMask = wasm_u8x16_splat(1);

	// mark for removing shifted LSB
	const v128_t removeMask = wasm_u8x16_splat((1 << 5) - 1);

	// find each occupied tile
	uint32_t tileRowOffset = 0;
	uint32_t bottomY = 0, topY = tileY;

	for (uint32_t th = 0; th < tileRows; th++) {
		uint32_t leftX = 0;
		const uint32_t colourRowOffset = (th << 4) * colourGridWidth;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			uint16_t tiles = tileGrid[tw + tileRowOffset];

			if (tiles) {
				for (int32_t b = 15; b >= 0; b--) {
					if (tiles & (1 << b)) {
						uint32_t cr = leftX << 2;
						uint32_t *colourRow = colourGrid + cr + colourRowOffset;
						uint32_t *smallRow = smallColourGrid + cr + colourRowOffset;

						for (uint32_t h = bottomY; h < topY; h += 4) {
							// load 4 rows
							v128_t row1 = wasm_v128_load(colourRow);
							row1 = wasm_v128_or(row1, wasm_i8x16_shl(wasm_v128_and(row1, lsbMask), 5));
							v128_t row2 = wasm_v128_load(colourRow + colourGridWidth);
							row2 = wasm_v128_or(row2, wasm_i8x16_shl(wasm_v128_and(row2, lsbMask), 5));
							v128_t row3 = wasm_v128_load(colourRow + cgw2);
							row3 = wasm_v128_or(row3, wasm_i8x16_shl(wasm_v128_and(row3, lsbMask), 5));
							v128_t row4 = wasm_v128_load(colourRow + cgw3);
							row4 = wasm_v128_or(row4, wasm_i8x16_shl(wasm_v128_and(row4, lsbMask), 5));

							// create the maximum of each row pair
							row1 = wasm_u8x16_max(row1, row2);
							row3 = wasm_u8x16_max(row3, row4);
							row1 = wasm_u8x16_max(row1, row3);

							// create the maximum of each column pair
							row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle1));

							// create the maximum of each pair of column pairs
							row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle2));

							// write to the small grid
							wasm_v128_store(smallRow, wasm_v128_and(row1, removeMask));

							// next 4 rows
							colourRow += cgw4;
							smallRow += cgw4;
						}
					}
					leftX += xSize;
				}
			} else {
				leftX += xSize4;
			}
		}

		bottomY += tileY;
		topY += tileY;
		tileRowOffset += tileGridWidth;
	}
}


EMSCRIPTEN_KEEPALIVE
// create 8x8 colour grid
void create8x8ColourGridSuper(
	uint32_t *const colourGrid,
	uint32_t *const smallColourGrid,
	uint16_t *const tileGrid,
	const uint32_t tileY,
	const uint32_t tileX,
	const uint32_t tileRows,
	const uint32_t tileCols,
	const uint32_t colourGridWidth
) {
	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;
	const uint32_t tileGridWidth = colourGridWidth >> 6;
	const uint32_t xSize4 = xSize << 4;

	// swizzles for column pairs
	const v128_t swizzle4 = wasm_u8x16_make(4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3);
	const v128_t swizzle2 = wasm_u8x16_make(2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1);
	const v128_t swizzle1 = wasm_u8x16_make(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0);

	// mask for isolating LSB
	const v128_t lsbMask = wasm_u8x16_splat(1);

	// mark for removing shifted LSB
	const v128_t removeMask = wasm_u8x16_splat((1 << 5) - 1);

	// row offsets
	const uint32_t cgw2 = colourGridWidth + colourGridWidth;
	const uint32_t cgw3 = cgw2 + colourGridWidth;
	const uint32_t cgw4 = cgw3 + colourGridWidth;
	const uint32_t cgw5 = cgw4 + colourGridWidth;
	const uint32_t cgw6 = cgw5 + colourGridWidth;
	const uint32_t cgw7 = cgw6 + colourGridWidth;
	const uint32_t cgw8 = cgw7 + colourGridWidth;

	// find each occupied tile
	uint32_t tileRowOffset = 0;
	uint32_t bottomY = 0, topY = tileY;

	for (uint32_t th = 0; th < tileRows; th++) {
		uint32_t leftX = 0;
		const uint32_t colourRowOffset = (th << 4) * colourGridWidth;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			uint16_t tiles = tileGrid[tw + tileRowOffset];

			if (tiles) {
				for (int32_t b = 15; b >= 0; b--) {
					if (tiles & (1 << b)) {
						uint32_t cr = leftX << 2;
						uint32_t *colourRow = colourGrid + cr + colourRowOffset;
						uint32_t *smallRow = smallColourGrid + cr + colourRowOffset;

						for (uint32_t h = bottomY; h < topY; h += 8) {
							// load 8 rows
							v128_t row1 = wasm_v128_load(colourRow);
							row1 = wasm_v128_or(row1, wasm_i8x16_shl(wasm_v128_and(row1, lsbMask), 5));
							v128_t row2 = wasm_v128_load(colourRow + colourGridWidth);
							row2 = wasm_v128_or(row2, wasm_i8x16_shl(wasm_v128_and(row2, lsbMask), 5));
							v128_t row3 = wasm_v128_load(colourRow + cgw2);
							row3 = wasm_v128_or(row3, wasm_i8x16_shl(wasm_v128_and(row3, lsbMask), 5));
							v128_t row4 = wasm_v128_load(colourRow + cgw3);
							row4 = wasm_v128_or(row4, wasm_i8x16_shl(wasm_v128_and(row4, lsbMask), 5));
							v128_t row5 = wasm_v128_load(colourRow + cgw4);
							row5 = wasm_v128_or(row5, wasm_i8x16_shl(wasm_v128_and(row5, lsbMask), 5));
							v128_t row6 = wasm_v128_load(colourRow + cgw5);
							row6 = wasm_v128_or(row6, wasm_i8x16_shl(wasm_v128_and(row6, lsbMask), 5));
							v128_t row7 = wasm_v128_load(colourRow + cgw6);
							row7 = wasm_v128_or(row7, wasm_i8x16_shl(wasm_v128_and(row7, lsbMask), 5));
							v128_t row8 = wasm_v128_load(colourRow + cgw7);
							row8 = wasm_v128_or(row8, wasm_i8x16_shl(wasm_v128_and(row8, lsbMask), 5));

							// create the maximum of the rows
							row1 = wasm_u8x16_max(row1, row2);
							row3 = wasm_u8x16_max(row3, row4);
							row5 = wasm_u8x16_max(row5, row6);
							row7 = wasm_u8x16_max(row7, row8);
							row1 = wasm_u8x16_max(row1, row3);
							row5 = wasm_u8x16_max(row5, row7);
							row1 = wasm_u8x16_max(row1, row5);

							// create the maximum of each column pair
							row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle1));

							// create the maximum of each group of 2
							row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle2));

							// create the maximum of each group of 4
							row1 = wasm_u8x16_max(row1, wasm_i8x16_swizzle(row1, swizzle4));

							// write to the small grid
							wasm_v128_store(smallRow, wasm_v128_and(row1, removeMask));

							colourRow += cgw8;
							smallRow += cgw8;
						}
					}
					leftX += xSize;
				}
			} else {
				leftX += xSize4;
			}
		}

		bottomY += tileY;
		topY += tileY;
		tileRowOffset += tileGridWidth;
	}
}


// create 16x16 colour grid
void create16x16ColourGridSuper(
	uint32_t *colourGrid,
	uint32_t *smallColourGrid,
	uint16_t *tileGrid,
	const uint32_t tileX,
	const uint32_t tileRows,
	const uint32_t tileCols,
	const uint32_t colourGridWidth
) {
	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;
	const uint32_t tileGridWidth = colourGridWidth >> 6;
	const uint32_t xSize4 = xSize << 4;

	// swizzles for column pairs
	const v128_t swizzle8 = wasm_u8x16_make(8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7);
	const v128_t swizzle4 = wasm_u8x16_make(4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3);
	const v128_t swizzle2 = wasm_u8x16_make(2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1);
	const v128_t swizzle1 = wasm_u8x16_make(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0);

	// mask for isolating LSB
	const v128_t lsbMask = wasm_u8x16_splat(1);

	// mark for removing shifted LSB
	const v128_t removeMask = wasm_u8x16_splat((1 << 5) - 1);

	// row offsets
	const uint32_t cgw2 = colourGridWidth + colourGridWidth;
	const uint32_t cgw3 = cgw2 + colourGridWidth;
	const uint32_t cgw4 = cgw3 + colourGridWidth;
	const uint32_t cgw5 = cgw4 + colourGridWidth;
	const uint32_t cgw6 = cgw5 + colourGridWidth;
	const uint32_t cgw7 = cgw6 + colourGridWidth;
	const uint32_t cgw8 = cgw7 + colourGridWidth;

	// find each occupied tile
	uint32_t tileRowOffset = 0;

	for (uint32_t th = 0; th < tileRows; th++) {
		uint32_t leftX = 0;
		const uint32_t colourRowOffset = (th << 4) * colourGridWidth;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			uint16_t tiles = tileGrid[tw + tileRowOffset];

			if (tiles) {
				for (int32_t b = 15; b >= 0; b--) {
					if (tiles & (1 << b)) {
						uint32_t cr = leftX << 2;
						uint32_t *colourRow = colourGrid + cr + colourRowOffset;
						uint32_t *smallRow = smallColourGrid + cr + colourRowOffset;

						// load first 8 rows
						v128_t row1 = wasm_v128_load(colourRow);
						row1 = wasm_v128_or(row1, wasm_i8x16_shl(wasm_v128_and(row1, lsbMask), 5));
						v128_t row2 = wasm_v128_load(colourRow + colourGridWidth);
						row2 = wasm_v128_or(row2, wasm_i8x16_shl(wasm_v128_and(row2, lsbMask), 5));
						v128_t row3 = wasm_v128_load(colourRow + cgw2);
						row3 = wasm_v128_or(row3, wasm_i8x16_shl(wasm_v128_and(row3, lsbMask), 5));
						v128_t row4 = wasm_v128_load(colourRow + cgw3);
						row4 = wasm_v128_or(row4, wasm_i8x16_shl(wasm_v128_and(row4, lsbMask), 5));
						v128_t row5 = wasm_v128_load(colourRow + cgw4);
						row5 = wasm_v128_or(row5, wasm_i8x16_shl(wasm_v128_and(row5, lsbMask), 5));
						v128_t row6 = wasm_v128_load(colourRow + cgw5);
						row6 = wasm_v128_or(row6, wasm_i8x16_shl(wasm_v128_and(row6, lsbMask), 5));
						v128_t row7 = wasm_v128_load(colourRow + cgw6);
						row7 = wasm_v128_or(row7, wasm_i8x16_shl(wasm_v128_and(row7, lsbMask), 5));
						v128_t row8 = wasm_v128_load(colourRow + cgw7);
						row8 = wasm_v128_or(row8, wasm_i8x16_shl(wasm_v128_and(row8, lsbMask), 5));

						// create the maximum of the rows
						row1 = wasm_u8x16_max(row1, row2);
						row3 = wasm_u8x16_max(row3, row4);
						row5 = wasm_u8x16_max(row5, row6);
						row7 = wasm_u8x16_max(row7, row8);
						row1 = wasm_u8x16_max(row1, row3);
						row5 = wasm_u8x16_max(row5, row7);
						v128_t result1 = wasm_u8x16_max(row1, row5);

						// load next 8 rows
						colourRow += cgw8;
						row1 = wasm_v128_load(colourRow);
						row1 = wasm_v128_or(row1, wasm_i8x16_shl(wasm_v128_and(row1, lsbMask), 5));
						row2 = wasm_v128_load(colourRow + colourGridWidth);
						row2 = wasm_v128_or(row2, wasm_i8x16_shl(wasm_v128_and(row2, lsbMask), 5));
						row3 = wasm_v128_load(colourRow + cgw2);
						row3 = wasm_v128_or(row3, wasm_i8x16_shl(wasm_v128_and(row3, lsbMask), 5));
						row4 = wasm_v128_load(colourRow + cgw3);
						row4 = wasm_v128_or(row4, wasm_i8x16_shl(wasm_v128_and(row4, lsbMask), 5));
						row5 = wasm_v128_load(colourRow + cgw4);
						row5 = wasm_v128_or(row5, wasm_i8x16_shl(wasm_v128_and(row5, lsbMask), 5));
						row6 = wasm_v128_load(colourRow + cgw5);
						row6 = wasm_v128_or(row6, wasm_i8x16_shl(wasm_v128_and(row6, lsbMask), 5));
						row7 = wasm_v128_load(colourRow + cgw6);
						row7 = wasm_v128_or(row7, wasm_i8x16_shl(wasm_v128_and(row7, lsbMask), 5));
						row8 = wasm_v128_load(colourRow + cgw7);
						row8 = wasm_v128_or(row8, wasm_i8x16_shl(wasm_v128_and(row8, lsbMask), 5));

						// create the maximum of the rows
						row1 = wasm_u8x16_max(row1, row2);
						row3 = wasm_u8x16_max(row3, row4);
						row5 = wasm_u8x16_max(row5, row6);
						row7 = wasm_u8x16_max(row7, row8);
						row1 = wasm_u8x16_max(row1, row3);
						row5 = wasm_u8x16_max(row5, row7);
						v128_t result2 = wasm_u8x16_max(row1, row5);

						// create the maximum of the two blocks of 8 rows
						v128_t result = wasm_u8x16_max(result1, result2);

						// create the maximum of each column pair
						result = wasm_u8x16_max(result, wasm_i8x16_swizzle(result, swizzle1));

						// create the maximum of each group of 2
						result = wasm_u8x16_max(result, wasm_i8x16_swizzle(result, swizzle2));

						// create the maximum of each group of 4
						result = wasm_u8x16_max(result, wasm_i8x16_swizzle(result, swizzle4));

						// create the maximum of each group of 8
						result = wasm_u8x16_max(result, wasm_i8x16_swizzle(result, swizzle8));

						// write to the small grid
						wasm_v128_store(smallRow, wasm_v128_and(result, removeMask));
					}
					leftX += xSize;
				}
			} else {
				leftX += xSize4;
			}
		}

		tileRowOffset += tileGridWidth;
	}
}


EMSCRIPTEN_KEEPALIVE
// create 32x32 colour grid
void create32x32ColourGridSuper(
	uint32_t *const colourGrid,
	uint32_t *const smallColourGrid,
	uint16_t *const tileGrid,
	const uint32_t tileY,
	const uint32_t tileX,
	const uint32_t tileRows,
	const uint32_t tileCols,
	const uint32_t colourGridWidth
) {
	const uint32_t xSize = tileX >> 1;
	const uint32_t tileCols16 = tileCols >> 4;
	const uint32_t tileGridWidth = colourGridWidth >> 6;
	const uint32_t xSize4 = xSize << 4;
	const uint32_t xSize1 = xSize << 1;

	// swizzles for column pairs
	const v128_t swizzle8 = wasm_u8x16_make(8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7);
	const v128_t swizzle4 = wasm_u8x16_make(4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3);
	const v128_t swizzle2 = wasm_u8x16_make(2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1);
	const v128_t swizzle1 = wasm_u8x16_make(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0);

	// mask for isolating LSB
	const v128_t lsbMask = wasm_u8x16_splat(1);

	// mark for removing shifted LSB
	const uint32_t removeMask = (1 << 5) - 1;

	// row offsets
	const uint32_t cgw2 = colourGridWidth + colourGridWidth;
	const uint32_t cgw3 = cgw2 + colourGridWidth;
	const uint32_t cgw4 = cgw3 + colourGridWidth;

	// find each occupied set of 2x2 tiles
	uint32_t tileRowOffset = 0;
	uint32_t bottomY = 0, topY = tileY << 1;

	for (uint32_t th = 0; th < tileRows; th += 2) {
		uint32_t leftX = 0;
		uint32_t colourRowOffset = (th << 4) * colourGridWidth;

		for (uint32_t tw = 0; tw < tileCols16; tw++) {
			// get two sets of tiles
			uint16_t tiles = tileGrid[tw + tileRowOffset] | tileGrid[tw + tileRowOffset + tileGridWidth];

			if (tiles) {
				// check pairs of tiles
				for (int32_t b = (1 << 15 | 1 << 14); b > 0; b >>= 2) {
					if (tiles & b) {
						uint32_t cr = leftX << 2;
						uint32_t *colourRow = colourGrid + cr + colourRowOffset;
						uint32_t *smallRow = smallColourGrid + cr + colourRowOffset;

						// maximum of each byte lane over the whole block, reduced to one value at the end
						v128_t blockMax = wasm_i8x16_splat(0);

						// process the left two tiles
							for (uint32_t h = bottomY; h < topY; h += 4) {
								v128_t row1 = wasm_v128_load(colourRow);
								row1 = wasm_v128_or(row1, wasm_i8x16_shl(wasm_v128_and(row1, lsbMask), 5));
								v128_t row2 = wasm_v128_load(colourRow + colourGridWidth);
								row2 = wasm_v128_or(row2, wasm_i8x16_shl(wasm_v128_and(row2, lsbMask), 5));
								v128_t row3 = wasm_v128_load(colourRow + cgw2);
								row3 = wasm_v128_or(row3, wasm_i8x16_shl(wasm_v128_and(row3, lsbMask), 5));
								v128_t row4 = wasm_v128_load(colourRow + cgw3);
								row4 = wasm_v128_or(row4, wasm_i8x16_shl(wasm_v128_and(row4, lsbMask), 5));
								blockMax = wasm_u8x16_max(blockMax, wasm_u8x16_max(wasm_u8x16_max(row1, row2), wasm_u8x16_max(row3, row4)));
								colourRow += cgw4;
							}

						// process the right two tiles
						colourRow = colourGrid + cr + colourRowOffset + 4;
							for (uint32_t h = bottomY; h < topY; h += 4) {
								v128_t row1 = wasm_v128_load(colourRow);
								row1 = wasm_v128_or(row1, wasm_i8x16_shl(wasm_v128_and(row1, lsbMask), 5));
								v128_t row2 = wasm_v128_load(colourRow + colourGridWidth);
								row2 = wasm_v128_or(row2, wasm_i8x16_shl(wasm_v128_and(row2, lsbMask), 5));
								v128_t row3 = wasm_v128_load(colourRow + cgw2);
								row3 = wasm_v128_or(row3, wasm_i8x16_shl(wasm_v128_and(row3, lsbMask), 5));
								v128_t row4 = wasm_v128_load(colourRow + cgw3);
								row4 = wasm_v128_or(row4, wasm_i8x16_shl(wasm_v128_and(row4, lsbMask), 5));
								blockMax = wasm_u8x16_max(blockMax, wasm_u8x16_max(wasm_u8x16_max(row1, row2), wasm_u8x16_max(row3, row4)));
								colourRow += cgw4;
							}

						// reduce 16 lanes to 1
						blockMax = wasm_u8x16_max(blockMax, wasm_i8x16_swizzle(blockMax, swizzle8));
						blockMax = wasm_u8x16_max(blockMax, wasm_i8x16_swizzle(blockMax, swizzle4));
						blockMax = wasm_u8x16_max(blockMax, wasm_i8x16_swizzle(blockMax, swizzle2));
						blockMax = wasm_u8x16_max(blockMax, wasm_i8x16_swizzle(blockMax, swizzle1));
						const uint32_t max = wasm_u8x16_extract_lane(blockMax, 0);

						*smallRow = max & removeMask;
					}
					leftX += xSize1;
				}
			} else {
				leftX += xSize4;
			}
		}

		bottomY += tileY << 1;
		topY += tileY << 1;
		tileRowOffset += tileGridWidth << 1;
	}
}


// Render helpers shared by the four render functions below.
//
// Two things make the renders faster when zoomed in, both giving exactly the same pixels as before:
//	1. display rows that read the same grid row (and so would be drawn identically) are copied from the row above
//	2. runs of display pixels that read the same grid cell are drawn with one lookup and vector fills, rather
//	   than one lookup per pixel (used from zoom RENDER_GRID_RUN_ZOOM for the grid renders and RENDER_OVERLAY_RUN_ZOOM
//	   for the overlay renders; below those the original per pixel lookups are faster)

// most horizontal runs on a display row
#define RENDER_RUN_MAX 16384

// zooms at which run filling is used
#define RENDER_GRID_RUN_ZOOM 3
#define RENDER_OVERLAY_RUN_ZOOM 2

// grid cell x offset (or off grid marker), first display pixel and display pixel after the end of each run
static int32_t renderRunX[RENDER_RUN_MAX];
static uint32_t renderRunStart[RENDER_RUN_MAX];
static uint32_t renderRunEnd[RENDER_RUN_MAX];

// number of runs (from the left) that end at least 3 pixels before the end of the row
static uint32_t renderRunsSafe;

// set the end of each run and how many can use the fast fill
static void renderSetRunEnds(const uint32_t runs, const uint32_t n) {
	renderRunsSafe = 0;
	for (uint32_t r = 0; r < runs; r++) {
		renderRunEnd[r] = (r + 1 < runs) ? renderRunStart[r + 1] : n;
		if (renderRunEnd[r] + 3 <= n) {
			renderRunsSafe = r + 1;
		}
	}
}

// find the runs of equal x offsets in the first n display pixels if zoomed in to at least minZoom
// returns the number of runs, or 0 if runs should not be used
static uint32_t renderFindRuns16(const uint16_t *const xOffsets, const uint32_t n, const double camZoom, const double minZoom) {
	uint32_t runs = 0;

	if (!(camZoom >= minZoom)) {
		return 0;
	}

	for (uint32_t i = 0; i < n; i++) {
		if (i == 0 || xOffsets[i] != xOffsets[i - 1]) {
			if (runs == RENDER_RUN_MAX) {
				return 0;
			}
			renderRunX[runs] = xOffsets[i];
			renderRunStart[runs] = i;
			runs++;
		}
	}

	renderSetRunEnds(runs, n);

	return runs;
}

static uint32_t renderFindRuns32(const int32_t *const xOffsets, const uint32_t n, const double camZoom, const double minZoom) {
	uint32_t runs = 0;

	if (!(camZoom >= minZoom)) {
		return 0;
	}

	for (uint32_t i = 0; i < n; i++) {
		if (i == 0 || xOffsets[i] != xOffsets[i - 1]) {
			if (runs == RENDER_RUN_MAX) {
				return 0;
			}
			renderRunX[runs] = xOffsets[i];
			renderRunStart[runs] = i;
			runs++;
		}
	}

	renderSetRunEnds(runs, n);

	return runs;
}

// fill display pixels start to end - 1 with a colour
// may write up to 3 pixels past end (the next run then overwrites them), so only for runs that end at least
// 3 pixels before the end of the row (the first renderRunsSafe runs)
static inline void renderFillRun(uint32_t *const out, uint32_t start, const uint32_t end, const uint32_t colour) {
	const v128_t colourVec = wasm_u32x4_splat(colour);

	do {
		wasm_v128_store(out + start, colourVec);
		start += 4;
	} while (start < end);
}

// fill display pixels start to end - 1 with a colour, writing nothing past end (for the runs at the end of a row)
static inline void renderFillRunEnd(uint32_t *const out, uint32_t start, const uint32_t end, const uint32_t colour) {
	const v128_t colourVec = wasm_u32x4_splat(colour);

	while (start + 4 <= end) {
		wasm_v128_store(out + start, colourVec);
		start += 4;
	}
	while (start < end) {
		out[start++] = colour;
	}
}

// copy a display row of w8 8 pixel chunks (kept out of line: inlined it slows the per pixel vector code in the overlay renders)
static void __attribute__((noinline)) renderCopyRow(uint32_t *restrict out, const uint32_t *restrict in, const uint32_t w8) {
	for (uint32_t w = 0; w < w8; w++) {
		wasm_v128_store(out, wasm_v128_load(in));
		wasm_v128_store(out + 4, wasm_v128_load(in + 4));
		out += 8;
		in += 8;
	}
}

// pixel colour index for a [R]History overlay cell (the scalar form of the 16 bit lane code in the overlay renders)
static inline uint32_t renderOverlayIndex(const uint32_t pixel, const uint32_t overlay, const uint16_t state3,
	const uint16_t state4, const uint16_t state5, const uint16_t state6, const int16_t aliveStart) {
	const uint16_t p = (uint16_t)pixel;
	const uint16_t o = (uint16_t)overlay;
	const uint32_t isState4or6 = (o == state4) | (o == state6);
	const uint32_t isState3or5 = (o == state3) | (o == state5);
	const uint32_t cellAlive = (int16_t)p >= aliveStart;
	uint16_t result = o;

	if (isState4or6 & cellAlive) {
		result = state3;
	}
	if (isState3or5 & !cellAlive) {
		result = state4;
	}

	return (isState4or6 | isState3or5) ? result : p;
}

// display colour for a run in the clipped overlay render: an on grid cell, off grid or off max grid
static inline uint32_t renderOverlayClipColour(const int32_t i, const uint8_t *const gridRow, const uint8_t *const overlayRow,
	const uint32_t *const pixelColours, const uint16_t state3, const uint16_t state4, const uint16_t state5, const uint16_t state6,
	const int16_t aliveStart, const uint32_t offMaxGrid) {
	if (i >= 0) {
		return pixelColours[renderOverlayIndex(gridRow[i], overlayRow[i], state3, state4, state5, state6, aliveStart)];
	}
	if (i == -2) {
		// off grid
		return pixelColours[0];
	}
	if (i == -1) {
		// off max grid
		return offMaxGrid;
	}

	// not produced by the x offsets, but matches the vector code
	return pixelColours[renderOverlayIndex(gridRow[0], overlayRow[0], state3, state4, state5, state6, aliveStart)];
}

// draw a display row of the overlay renders from the runs
// kept out of line so the per pixel vector code in the renders is compiled as before
static void __attribute__((noinline)) renderOverlayRuns(uint32_t *const out, const uint8_t *const gridRow, const uint8_t *const overlayRow,
	const uint32_t *const pixelColours, const uint16_t state3, const uint16_t state4, const uint16_t state5, const uint16_t state6,
	const int16_t aliveStart, const uint32_t clip, const uint32_t offMaxGrid, const uint32_t runs) {
	uint32_t r = 0;

	for (; r < runs; r++) {
		const int32_t i = renderRunX[r];
		const uint32_t c = clip ? renderOverlayClipColour(i, gridRow, overlayRow, pixelColours, state3, state4, state5, state6, aliveStart, offMaxGrid)
			: pixelColours[renderOverlayIndex(gridRow[i], overlayRow[i], state3, state4, state5, state6, aliveStart)];

		if (r < renderRunsSafe) {
			renderFillRun(out, renderRunStart[r], renderRunEnd[r], c);
		} else {
			renderFillRunEnd(out, renderRunStart[r], renderRunEnd[r], c);
		}
	}
}


EMSCRIPTEN_KEEPALIVE
// render the grid with no clipping or rotation (single layer)
void renderGridNoClipNoRotate(
	uint8_t *const grid,
	const uint32_t mask,
	const uint32_t *const pixelColours,
	uint32_t *data32,
	const uint32_t displayWidth,
	const uint32_t displayHeight,
	const double camXOff,
	const double camYOff,
	const uint32_t widthMask,
	const uint32_t heightMask,
	const uint32_t gridWidth,
	const double camZoom,
	const double yFactor,
	uint16_t *const xOffsets
) {
	const uint32_t w8 = displayWidth >> 3;
	const double dyy = (1.0 / camZoom) / yFactor;
	const double dyx = 1.0 / camZoom;

	double sy = -((double)displayHeight / 2.0) * dyy + camYOff;
	const double sx = -((double)displayWidth / 2.0) * dyx + camXOff;

	const uint32_t wm = widthMask & ~mask;
	const uint32_t hm = heightMask & ~mask;

	// inform compiler that outputs do not overlap with inputs
	uint32_t *restrict out32 = data32;
	const uint32_t *restrict colors = pixelColours;

	// precompute offsets
	for (uint32_t i = 0; i < displayWidth; i++) {
		xOffsets[i] = ((uint16_t)(sx + i * dyx)) & wm;
	}

	// display row length and runs of display pixels reading the same grid cell
	const uint32_t rowLen = w8 << 3;
	const uint32_t runs = renderFindRuns16(xOffsets, rowLen, camZoom, RENDER_GRID_RUN_ZOOM);
	uint32_t lastRow = 0, haveLast = 0;

	// process each row
	for (uint32_t h = 0; h < displayHeight; h++) {
		const uint32_t gridY = (uint32_t)sy & hm;

		// a display row drawn from the same grid row as the one above is a copy of it
		if (haveLast && gridY == lastRow) {
			renderCopyRow(out32, out32 - rowLen, w8);
			out32 += rowLen;
			sy += dyy;
			continue;
		}
		lastRow = gridY;
		haveLast = 1;

		// local restrict pointers for the current row
		const uint8_t *restrict gridRow = grid + gridY * gridWidth;
		const uint16_t *restrict xPtr = xOffsets;

		if (runs) {
			// zoomed in so draw each run with one lookup
			uint32_t r = 0;
			for (; r < renderRunsSafe; r++) {
				const uint32_t c = colors[gridRow[renderRunX[r]]];
				renderFillRun(out32, renderRunStart[r], renderRunEnd[r], c);
			}
			for (; r < runs; r++) {
				const uint32_t c = colors[gridRow[renderRunX[r]]];
				renderFillRunEnd(out32, renderRunStart[r], renderRunEnd[r], c);
			}
			out32 += rowLen;
		} else
		// process each 8 pixel chunk on the row
		for (uint32_t w = 0; w < w8; w++) {

			// group the reads separately from the writes
			uint32_t p0 = gridRow[xPtr[0]];
			uint32_t p1 = gridRow[xPtr[1]];
			uint32_t p2 = gridRow[xPtr[2]];
			uint32_t p3 = gridRow[xPtr[3]];

			// pack and store the first 4 pixels
			wasm_v128_store(out32, wasm_i32x4_make(colors[p0], colors[p1], colors[p2], colors[p3]));

			// fetch the next 4 pixels
			uint32_t p4 = gridRow[xPtr[4]];
			uint32_t p5 = gridRow[xPtr[5]];
			uint32_t p6 = gridRow[xPtr[6]];
			uint32_t p7 = gridRow[xPtr[7]];

			// pack and store the second 4 pixels
			wasm_v128_store(out32 + 4, wasm_i32x4_make(colors[p4], colors[p5], colors[p6], colors[p7]));

			// next set of pixels
			xPtr += 8;
			out32 += 8;
		}

		// next row
		sy += dyy;
	}
}


EMSCRIPTEN_KEEPALIVE
// render the grid with clipping but no rotation (single layer)
void renderGridClipNoRotate(
	uint8_t *const grid,
	const uint32_t mask,
	const uint32_t *const pixelColours,
	uint32_t *data32,
	const uint32_t displayWidth,
	const uint32_t displayHeight,
	const double camXOff,
	const double camYOff,
	const uint32_t widthMask,
	const uint32_t heightMask,
	const uint32_t gridWidth,
	const double camZoom,
	const double yFactor,
	const uint32_t maxGridWidth,
	const uint32_t maxGridHeight,
	uint32_t xg,
	uint32_t yg,
	const uint32_t offMaxGrid,
	int32_t *const xOffsets,
	int32_t *const xMaxOffsets
) {
	const uint32_t w8 = displayWidth >> 3;

	// enforce pure double precision
	const double dyy = (1.0 / camZoom) / yFactor;
	const double dyx = 1.0 / camZoom;

	double sy = -((double)displayHeight / 2.0) * dyy + camYOff;
	const double sx = -((double)displayWidth / 2.0) * dyx + camXOff;

	const uint32_t wm = widthMask & ~mask;
	const uint32_t hm = heightMask & ~mask;
	const uint32_t wt = ~mask;
	const uint32_t ht = ~mask;

	uint32_t xadj = 0;
	while (xg < maxGridWidth) {
		xadj += xg >> 1;
		xg <<= 1;
	}

	uint32_t yadj = 0;
	while (yg < maxGridHeight) {
		yadj += yg >> 1;
		yg <<= 1;
	}

	const int32_t offGridValue = -2;
	const int32_t offMaxGridValue = -1;

	double x = sx;
	for (uint32_t i = 0; i < displayWidth; i++) {
		int32_t xi = (int32_t)floor(x);
		int32_t xi_adj = xi + xadj;

		int32_t onMaxGrid = (xi_adj >= 0 && xi_adj < (int32_t)maxGridWidth);

		if (x >= 0 && ((xi & wt) == (xi & wm))) {
			xOffsets[i] = xi & wm;
		} else {
			xOffsets[i] = onMaxGrid ? offGridValue : offMaxGridValue;
		}

		xMaxOffsets[i] = onMaxGrid ? 0 : offMaxGridValue;
		x += dyx;
	}

	const uint32_t offGridColor = pixelColours[0];
	const v128_t offMaxGridChunk = wasm_u32x4_splat(offMaxGrid);
	const v128_t offGridChunk = wasm_u32x4_splat(offGridColor);

	// inform compiler that outputs do not overlap with inputs
	uint32_t *restrict out32 = data32;
	const uint32_t *restrict colors = pixelColours;

	// display row length and runs of display pixels reading the same grid cell
	const uint32_t rowLen = w8 << 3;
	const uint32_t runs = renderFindRuns32(xOffsets, rowLen, camZoom, RENDER_GRID_RUN_ZOOM);
	int32_t lastRow = 0;
	uint32_t haveLast = 0;

	// process each row
	for (uint32_t h = 0; h < displayHeight; h++) {
		int32_t yi = (int32_t)floor(sy);

		// a display row drawn from the same grid row as the one above is a copy of it
		if (haveLast && yi == lastRow) {
			renderCopyRow(out32, out32 - rowLen, w8);
			out32 += rowLen;
			sy += dyy;
			continue;
		}
		lastRow = yi;
		haveLast = 1;

		if (yi >= 0 && ((yi & ht) == (yi & hm))) {
			// on the grid
			const uint8_t *restrict gridRow = grid + (yi & hm) * gridWidth;
			const int32_t *restrict xPtr = xOffsets;

			if (runs) {
				// zoomed in so draw each run with one lookup
				uint32_t r = 0;
				for (; r < renderRunsSafe; r++) {
					const int32_t i = renderRunX[r];
					const uint32_t c = (i >= 0) ? colors[gridRow[i]] : ((i == offGridValue) ? offGridColor : offMaxGrid);
					renderFillRun(out32, renderRunStart[r], renderRunEnd[r], c);
				}
				for (; r < runs; r++) {
					const int32_t i = renderRunX[r];
					const uint32_t c = (i >= 0) ? colors[gridRow[i]] : ((i == offGridValue) ? offGridColor : offMaxGrid);
					renderFillRunEnd(out32, renderRunStart[r], renderRunEnd[r], c);
				}
				out32 += rowLen;
			} else
			for (uint32_t w = 0; w < w8; w++) {
				int32_t i0 = xPtr[0];
				int32_t i1 = xPtr[1];
				int32_t i2 = xPtr[2];
				int32_t i3 = xPtr[3];

				uint32_t c0 = (i0 >= 0) ? colors[gridRow[i0]] : ((i0 == offGridValue) ? offGridColor : offMaxGrid);
				uint32_t c1 = (i1 >= 0) ? colors[gridRow[i1]] : ((i1 == offGridValue) ? offGridColor : offMaxGrid);
				uint32_t c2 = (i2 >= 0) ? colors[gridRow[i2]] : ((i2 == offGridValue) ? offGridColor : offMaxGrid);
				uint32_t c3 = (i3 >= 0) ? colors[gridRow[i3]] : ((i3 == offGridValue) ? offGridColor : offMaxGrid);

				wasm_v128_store(out32, wasm_i32x4_make(c0, c1, c2, c3));

				int32_t i4 = xPtr[4];
				int32_t i5 = xPtr[5];
				int32_t i6 = xPtr[6];
				int32_t i7 = xPtr[7];

				uint32_t c4 = (i4 >= 0) ? colors[gridRow[i4]] : ((i4 == offGridValue) ? offGridColor : offMaxGrid);
				uint32_t c5 = (i5 >= 0) ? colors[gridRow[i5]] : ((i5 == offGridValue) ? offGridColor : offMaxGrid);
				uint32_t c6 = (i6 >= 0) ? colors[gridRow[i6]] : ((i6 == offGridValue) ? offGridColor : offMaxGrid);
				uint32_t c7 = (i7 >= 0) ? colors[gridRow[i7]] : ((i7 == offGridValue) ? offGridColor : offMaxGrid);

				wasm_v128_store(out32 + 4, wasm_i32x4_make(c4, c5, c6, c7));

				xPtr += 8;
				out32 += 8;
			}
		} else {
			if (yi + yadj >= 0 && yi + yadj < maxGridHeight) {
				// on max grid
				const int32_t *restrict xMaxPtr = xMaxOffsets;

				for (uint32_t w = 0; w < w8; w++) {
					const v128_t indices1 = wasm_v128_load(xMaxPtr);
					const v128_t indices2 = wasm_v128_load(xMaxPtr + 4);

					wasm_v128_store(out32, wasm_v128_bitselect(offMaxGridChunk, offGridChunk, indices1));
					wasm_v128_store(out32 + 4, wasm_v128_bitselect(offMaxGridChunk, offGridChunk, indices2));

					xMaxPtr += 8;
					out32 += 8;
				}
			} else {
				// off max grid
				for (uint32_t w = 0; w < w8; w++) {
					wasm_v128_store(out32, offMaxGridChunk);
					wasm_v128_store(out32 + 4, offMaxGridChunk);
					out32 += 8;
				}
			}
		}

		// next row
		sy += dyy;
	}
}


EMSCRIPTEN_KEEPALIVE
// render the grid with no clipping or rotation (single layer)
void renderOverlayNoClipNoRotate(
	uint8_t *const grid,
	const uint32_t gridWidth,
	uint8_t *const overlayGrid,
	const uint32_t mask,
	const uint32_t *const pixelColours,
	uint32_t *data32,
	const uint32_t displayWidth,
	const uint32_t displayHeight,
	const double camXOff,
	const double camYOff,
	const uint32_t widthMask,
	const uint32_t heightMask,
	const double camZoom,
	const uint32_t state3,
	const uint32_t state4,
	const uint32_t state5,
	const uint32_t state6,
	const uint32_t aliveStart,
	uint16_t *const xOffsets
) {
	const uint32_t w8 = displayWidth >> 3;	// display width in 8 pixel chunks
	const double dyy = 1.0f / camZoom;
	const double dyx = 1.0f / camZoom;

	double sy = -((double)displayHeight / 2) * dyy + camYOff;
	const double sx = -((double)displayWidth / 2) * dyx + camXOff;

	const uint32_t wm = widthMask & ~mask;
	const uint32_t hm = heightMask & ~mask;

	const v128_t state3Vec = wasm_u16x8_splat(state3);
	const v128_t state4Vec = wasm_u16x8_splat(state4);
	const v128_t state5Vec = wasm_u16x8_splat(state5);
	const v128_t state6Vec = wasm_u16x8_splat(state6);
	const v128_t aliveVec = wasm_u16x8_splat(aliveStart);

	// precompute offsets
	for (uint32_t i = 0; i < displayWidth; i++) {
		xOffsets[i] = ((uint16_t)(sx + i * dyx)) & wm;
	}

	// display row length and runs of display pixels reading the same grid cell
	const uint32_t rowLen = w8 << 3;
	const uint32_t runs = renderFindRuns16(xOffsets, rowLen, camZoom, RENDER_OVERLAY_RUN_ZOOM);
	uint32_t lastRow = 0, haveLast = 0;

	// process each row
	for (uint32_t h = 0; h < displayHeight; h++) {
		const uint32_t gridY = (uint32_t)sy & hm;

		// a display row drawn from the same grid row as the one above is a copy of it
		if (haveLast && gridY == lastRow) {
			renderCopyRow(data32, data32 - rowLen, w8);
			data32 += rowLen;
			sy += dyy;
			continue;
		}
		lastRow = gridY;
		haveLast = 1;

		uint8_t *gridRow = grid + gridY * gridWidth;
		uint8_t *overlayRow = overlayGrid + gridY * gridWidth;

		if (runs) {
			// zoomed in so draw each run with one lookup
			renderOverlayRuns(data32, gridRow, overlayRow, pixelColours, state3, state4, state5, state6, (int16_t)aliveStart, 0, 0, runs);
			data32 += rowLen;
		} else
		// process each 8 pixel chunk on the row
		for (uint32_t w = 0; w < w8; w++) {
			// load 8 pixel indices
			const v128_t indices = wasm_v128_load(xOffsets + (w << 3));

			// gather pixel data
			const uint32_t i0 = wasm_u16x8_extract_lane(indices, 0);
			const uint32_t i1 = wasm_u16x8_extract_lane(indices, 1);
			const uint32_t i2 = wasm_u16x8_extract_lane(indices, 2);
			const uint32_t i3 = wasm_u16x8_extract_lane(indices, 3);
			const uint32_t i4 = wasm_u16x8_extract_lane(indices, 4);
			const uint32_t i5 = wasm_u16x8_extract_lane(indices, 5);
			const uint32_t i6 = wasm_u16x8_extract_lane(indices, 6);
			const uint32_t i7 = wasm_u16x8_extract_lane(indices, 7);

			v128_t pixels = wasm_u16x8_make(
				*(gridRow + i0),
				*(gridRow + i1),
				*(gridRow + i2),
				*(gridRow + i3),
				*(gridRow + i4),
				*(gridRow + i5),
				*(gridRow + i6),
				*(gridRow + i7)
			);

			v128_t overlayPixels = wasm_u16x8_make(
				*(overlayRow + i0),
				*(overlayRow + i1),
				*(overlayRow + i2),
				*(overlayRow + i3),
				*(overlayRow + i4),
				*(overlayRow + i5),
				*(overlayRow + i6),
				*(overlayRow + i7)
			);

			// process overlay
			const v128_t isState4or6 = wasm_v128_or(
				wasm_i16x8_eq(overlayPixels, state4Vec),
				wasm_i16x8_eq(overlayPixels, state6Vec)
			);

			const v128_t isState3or5 = wasm_v128_or(
				wasm_i16x8_eq(overlayPixels, state3Vec),
				wasm_i16x8_eq(overlayPixels, state5Vec)
			);

			const v128_t cellsAlive = wasm_i16x8_ge(pixels, aliveVec);

			const v128_t changeTo3 = wasm_v128_and(isState4or6, cellsAlive);
			const v128_t changeTo4 = wasm_v128_andnot(isState3or5, cellsAlive);

			overlayPixels = wasm_v128_bitselect(state3Vec, overlayPixels, changeTo3);
			overlayPixels = wasm_v128_bitselect(state4Vec, overlayPixels, changeTo4);

			pixels = wasm_v128_bitselect(overlayPixels, pixels, wasm_v128_or(isState4or6, isState3or5));

			// map pixel values to RGBA colors
			const v128_t colors1 = wasm_u32x4_make(
				pixelColours[wasm_u16x8_extract_lane(pixels, 0)],
				pixelColours[wasm_u16x8_extract_lane(pixels, 1)],
				pixelColours[wasm_u16x8_extract_lane(pixels, 2)],
				pixelColours[wasm_u16x8_extract_lane(pixels, 3)]
			);

			const v128_t colors2 = wasm_u32x4_make(
				pixelColours[wasm_u16x8_extract_lane(pixels, 4)],
				pixelColours[wasm_u16x8_extract_lane(pixels, 5)],
				pixelColours[wasm_u16x8_extract_lane(pixels, 6)],
				pixelColours[wasm_u16x8_extract_lane(pixels, 7)]
			);

			// write 8 RGBA pixels to display buffer
			wasm_v128_store(data32, colors1);
			wasm_v128_store(data32 + 4, colors2);

			// move to the next chunk
			data32 += 8;
		}

		// next row
		sy += dyy;
	}
}


EMSCRIPTEN_KEEPALIVE
// render the grid with clipping but no rotation (single layer)
void renderOverlayClipNoRotate(
	uint8_t *const grid,
	const uint32_t gridWidth,
	uint8_t *const overlayGrid,
	const uint32_t mask,
	const uint32_t *const pixelColours,
	uint32_t *data32,
	const uint32_t displayWidth,
	const uint32_t displayHeight,
	const double camXOff,
	const double camYOff,
	const uint32_t widthMask,
	const uint32_t heightMask,
	const double camZoom,
	const uint32_t state3,
	const uint32_t state4,
	const uint32_t state5,
	const uint32_t state6,
	const uint32_t aliveStart,
	const uint32_t maxGridWidth,
	const uint32_t maxGridHeight,
	uint32_t xg,
	uint32_t yg,
	const uint32_t offMaxGrid,
	int32_t *const xOffsets,
	int32_t *const xMaxOffsets
) {
	const uint32_t w8 = displayWidth >> 3;	// display width in 8 pixel chunks
	const double dyy = 1.0f / camZoom;
	const double dyx = 1.0f / camZoom;

	double sy = -((double)displayHeight / 2) * dyy + camYOff;
	const double sx = -((double)displayWidth / 2) * dyx + camXOff;

	// width and height masks
	const uint32_t wm = widthMask & ~mask;
	const uint32_t hm = heightMask & ~mask;

	// comparison masks for clipping
	const uint32_t wt = ~mask;
	const uint32_t ht = ~mask;

	// compute the x and y adjustments for full grid size
	uint32_t xadj = 0;
	while (xg < maxGridWidth) {
		xadj += xg >> 1;
		xg <<= 1;
	}

	uint32_t yadj = 0;
	while (yg < maxGridHeight) {
		yadj += yg >> 1;
		yg <<= 1;
	}

	// pixel index for off grid
	const uint32_t offGridValue = -2;

	// pixel index for off max grid (this one must be -1 since it's used as a vector mask)
	const uint32_t offMaxGridValue = -1;

	// precompute offsets
	double x = sx;
	for (uint32_t i = 0; i < displayWidth; i++) {
		int32_t xi = (int32_t)floor(x);
		if (x >= 0 && ((xi & wt) == (xi & wm))) {
			xOffsets[i] = xi & wm;
		} else {
			if (xi + xadj >= 0 && xi + xadj < maxGridWidth) {
				xOffsets[i] = offGridValue;
			} else {
				xOffsets[i] = offMaxGridValue;
			}
		}
		x += dyx;
	}

	x = sx;
	for (uint32_t i = 0; i < displayWidth; i++) {
		int32_t xi = (int32_t)floor(x);
		if (xi + xadj >= 0 && xi + xadj < maxGridWidth) {
			xMaxOffsets[i] = 0;
		} else {
			xMaxOffsets[i] = offMaxGridValue;
		}
		x += dyx;
	}

	// off max grid pixel colour
	const v128_t offMaxGridChunk = wasm_u32x4_splat(offMaxGrid);

	// off grid pixel colour
	const v128_t offGridChunk = wasm_u32x4_splat(pixelColours[0]);

	// constants
	const v128_t zero = wasm_u32x4_splat(0);
	const v128_t offGridVec = wasm_i32x4_splat(offGridValue);
	const v128_t offMaxGridVec = wasm_i32x4_splat(offMaxGridValue);

	const v128_t state3Vec = wasm_u16x8_splat(state3);
	const v128_t state4Vec = wasm_u16x8_splat(state4);
	const v128_t state5Vec = wasm_u16x8_splat(state5);
	const v128_t state6Vec = wasm_u16x8_splat(state6);
	const v128_t aliveVec = wasm_u16x8_splat(aliveStart);

	// display row length and runs of display pixels reading the same grid cell
	const uint32_t rowLen = w8 << 3;
	const uint32_t runs = renderFindRuns32(xOffsets, rowLen, camZoom, RENDER_OVERLAY_RUN_ZOOM);
	int32_t lastRow = 0;
	uint32_t haveLast = 0;

	// process each row
	for (uint32_t h = 0; h < displayHeight; h++) {
		// get the next grid row
		int32_t yi = (int32_t)floor(sy);

		// a display row drawn from the same grid row as the one above is a copy of it
		if (haveLast && yi == lastRow) {
			renderCopyRow(data32, data32 - rowLen, w8);
			data32 += rowLen;
			sy += dyy;
			continue;
		}
		lastRow = yi;
		haveLast = 1;

		// check the row is on the grid
		if (yi >= 0 && ((yi & ht) == (yi & hm))) {
			uint8_t *gridRow = grid + (yi & hm) * gridWidth;
			uint8_t *overlayRow = overlayGrid + (yi & hm) * gridWidth;

			if (runs) {
				// zoomed in so draw each run with one lookup
				renderOverlayRuns(data32, gridRow, overlayRow, pixelColours, state3, state4, state5, state6, (int16_t)aliveStart, 1, offMaxGrid, runs);
				data32 += rowLen;
			} else
			for (uint32_t w = 0; w < w8; w++) {
				// load 8 pixel indices
				v128_t indices1 = wasm_v128_load(xOffsets + (w << 3));
				v128_t indices2 = wasm_v128_load(xOffsets + (w << 3) + 4);

				// get masks to show which pixels are on the grid
				const v128_t onGrid1 = wasm_i32x4_ge(indices1, zero);
				const v128_t onGrid2 = wasm_i32x4_ge(indices2, zero);

				// get masks to show which pixels are off the normal grid
				const v128_t offGrid1 = wasm_i32x4_eq(indices1, offGridVec);
				const v128_t offGrid2 = wasm_i32x4_eq(indices2, offGridVec);

				// get masks to show which pixels are off the max grid
				const v128_t offMaxGrid1 = wasm_i32x4_eq(indices1, offMaxGridVec);
				const v128_t offMaxGrid2 = wasm_i32x4_eq(indices2, offMaxGridVec);

				// make the indices safe by setting any negative values to 0
				indices1 = wasm_v128_bitselect(indices1, zero, onGrid1);
				indices2 = wasm_v128_bitselect(indices2, zero, onGrid2);

				// gather the pixel data
				const uint32_t i0 = wasm_u32x4_extract_lane(indices1, 0);
				const uint32_t i1 = wasm_u32x4_extract_lane(indices1, 1);
				const uint32_t i2 = wasm_u32x4_extract_lane(indices1, 2);
				const uint32_t i3 = wasm_u32x4_extract_lane(indices1, 3);

				const uint32_t i4 = wasm_u32x4_extract_lane(indices2, 0);
				const uint32_t i5 = wasm_u32x4_extract_lane(indices2, 1);
				const uint32_t i6 = wasm_u32x4_extract_lane(indices2, 2);
				const uint32_t i7 = wasm_u32x4_extract_lane(indices2, 3);

				// lookup the pixels
				v128_t pixels = wasm_u16x8_make(
					*(gridRow + i0),
					*(gridRow + i1),
					*(gridRow + i2),
					*(gridRow + i3),
					*(gridRow + i4),
					*(gridRow + i5),
					*(gridRow + i6),
					*(gridRow + i7)
				);

				// lookup the overlay pixels
				v128_t overlayPixels = wasm_u16x8_make(
					*(overlayRow + i0),
					*(overlayRow + i1),
					*(overlayRow + i2),
					*(overlayRow + i3),
					*(overlayRow + i4),
					*(overlayRow + i5),
					*(overlayRow + i6),
					*(overlayRow + i7)
				);

				// process overlay
				const v128_t isState4or6 = wasm_v128_or(
					wasm_i16x8_eq(overlayPixels, state4Vec),
					wasm_i16x8_eq(overlayPixels, state6Vec)
				);

				const v128_t isState3or5 = wasm_v128_or(
					wasm_i16x8_eq(overlayPixels, state3Vec),
					wasm_i16x8_eq(overlayPixels, state5Vec)
				);

				const v128_t cellsAlive = wasm_i16x8_ge(pixels, aliveVec);

				const v128_t changeTo3 = wasm_v128_and(isState4or6, cellsAlive);
				const v128_t changeTo4 = wasm_v128_andnot(isState3or5, cellsAlive);

				overlayPixels = wasm_v128_bitselect(state3Vec, overlayPixels, changeTo3);
				overlayPixels = wasm_v128_bitselect(state4Vec, overlayPixels, changeTo4);

				pixels = wasm_v128_bitselect(overlayPixels, pixels, wasm_v128_or(isState4or6, isState3or5));

				// lookup the pixels from the colour grid using the indices
				v128_t colours1 = wasm_u32x4_make(
					pixelColours[wasm_u16x8_extract_lane(pixels, 0)],
					pixelColours[wasm_u16x8_extract_lane(pixels, 1)],
					pixelColours[wasm_u16x8_extract_lane(pixels, 2)],
					pixelColours[wasm_u16x8_extract_lane(pixels, 3)]
				);

				v128_t colours2 = wasm_u32x4_make(
					pixelColours[wasm_u16x8_extract_lane(pixels, 4)],
					pixelColours[wasm_u16x8_extract_lane(pixels, 5)],
					pixelColours[wasm_u16x8_extract_lane(pixels, 6)],
					pixelColours[wasm_u16x8_extract_lane(pixels, 7)]
				);

				// replace off grid pixels
				colours1 = wasm_v128_bitselect(offGridChunk, colours1, offGrid1);
				colours2 = wasm_v128_bitselect(offGridChunk, colours2, offGrid2);

				// write 8 RGBA pixels to display buffer replacing off max grid
				wasm_v128_store(data32, wasm_v128_bitselect(offMaxGridChunk, colours1, offMaxGrid1));
				wasm_v128_store(data32 + 4, wasm_v128_bitselect(offMaxGridChunk, colours2, offMaxGrid2));

				// move to the next chunk
				data32 += 8;
			}
		} else {
			// check if this row is off the grid or the max grid
			if (yi + yadj >= 0 && yi + yadj < maxGridHeight) {
				// off the grid so need to display both grid and max grid colours
				for (uint32_t w = 0; w < w8; w++) {
					// load 8 pixel indices indicating off grid or off max grid
					const v128_t indices1 = wasm_v128_load(xMaxOffsets + (w << 3));
					const v128_t indices2 = wasm_v128_load(xMaxOffsets + (w << 3) + 4);

					// use the indices to pick the correct pixel colours
					wasm_v128_store(data32, wasm_v128_bitselect(offMaxGridChunk, offGridChunk, indices1));
					wasm_v128_store(data32 + 4, wasm_v128_bitselect(offMaxGridChunk, offGridChunk, indices2));

					// next chunk
					data32 += 8;
				}
			} else {
				// off the max grid so fill the entire row with max grid colour
				for (uint32_t w = 0; w < w8; w++) {
					wasm_v128_store(data32, offMaxGridChunk);
					wasm_v128_store(data32 + 4, offMaxGridChunk);

					// next chunk
					data32 += 8;
				}
			}
		}

		// next row
		sy += dyy;
	}
}
