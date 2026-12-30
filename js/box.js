// LifeViewer BoundingBox
// BoundingBox for pattern and selection extent.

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

	// BoundingBox object
	/**
	 * @constructor
	 */
	function BoundingBox(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY) {
		/** @type {number} */ this.leftX = leftX;
		/** @type {number} */ this.bottomY = bottomY;
		/** @type {number} */ this.rightX = rightX;
		/** @type {number} */ this.topY = topY;
	}

	// copy box from another
	BoundingBox.prototype.set = function(/** @type {BoundingBox} */ source) {
		/** @type {number} */ this.leftX = source.leftX;
		/** @type {number} */ this.bottomY = source.bottomY;
		/** @type {number} */ this.rightX = source.rightX;
		/** @type {number} */ this.topY = source.topY;
	};

	// merge box from another
	BoundingBox.prototype.merge = function(/** @type {BoundingBox} */ source) {
		if (source.leftX < this.leftX) {
			this.leftX = source.leftX;
		}

		if (source.rightX > this.rightX) {
			this.rightX = source.rightX;
		}

		if (source.bottomY < this.bottomY) {
			this.bottomY = source.bottomY;
		}

		if (source.topY > this.topY) {
			this.topY = source.topY;
		}
	};
	// hexagonal grid transforms
	// hex cells are stored on a square grid with each row sheared half a cell (screen x = x - y / 2, y down) so the
	// six neighbours of a cell are (-1, -1), (0, -1), (-1, 0), (1, 0), (0, 1) and (1, 1)
	// these transforms are the symmetries of that lattice expressed in grid coordinates
	var HexOp = {
		/** @const {number} */ flipX : 0,	// mirror left to right on screen
		/** @const {number} */ flipY : 1,	// mirror top to bottom on screen
		/** @const {number} */ rotateCW : 2,	// rotate 60 degrees clockwise on screen
		/** @const {number} */ rotateCCW : 3,	// rotate 60 degrees counter-clockwise on screen
		/** @const {number} */ flip60 : 4,	// mirror in the line at 60 degrees (going up to the right)
		/** @const {number} */ flip120 : 5,	// mirror in the line at 120 degrees (going up to the left)
		/** @const {number} */ flip30 : 6,	// mirror in the line at 30 degrees
		/** @const {number} */ flip150 : 7	// mirror in the line at 150 degrees
	};

	// transform a cell offset (from the centre of the transform) with a hex operation
	// the result is written to result[0] (x) and result[1] (y)
	HexOp.transform = function(/** @type {number} */ op, /** @type {number} */ dx, /** @type {number} */ dy, /** @type {Array<number>} */ result) {
		switch (op) {
		case HexOp.flipX:
			result[0] = dy - dx;
			result[1] = dy;
			break;

		case HexOp.flipY:
			result[0] = dx - dy;
			result[1] = -dy;
			break;

		case HexOp.rotateCW:
			result[0] = dx - dy;
			result[1] = dx;
			break;

		case HexOp.rotateCCW:
			result[0] = dy;
			result[1] = dy - dx;
			break;

		case HexOp.flip60:
			result[0] = -dx;
			result[1] = dy - dx;
			break;

		case HexOp.flip120:
			result[0] = dy;
			result[1] = dx;
			break;

		case HexOp.flip30:
			result[0] = -dy;
			result[1] = -dx;
			break;

		case HexOp.flip150:
			result[0] = dx;
			result[1] = dx - dy;
			break;

		default:
			result[0] = dx;
			result[1] = dy;
		}
	};

	// triangular grid transforms (using the same operation numbers as HexOp)
	// cells with an odd grid x + y point up and the others point down, and each cell is two half cells wide and one row high
	// the transforms are about a point on the lattice of cell corners: x is in cells and y is the line above row y
	// corners are where x + y is odd: rotations and diagonal flips must be about a corner but other flips can be about any x or y
	var TriangleOp = {};

	// transform a cell with a triangular operation
	// parity is 0 or 1 and is added to x + y to give the grid parity
	// the result is written to result[0] (x) and result[1] (y)
	TriangleOp.transform = function(/** @type {number} */ op, /** @type {number} */ x, /** @type {number} */ y, /** @type {number} */ centreX, /** @type {number} */ centreY, /** @type {number} */ parity, /** @type {Array<number>} */ result) {
		var	// horizontal distance from the centre
			/** @type {number} */ dx = x - centreX,

			// vertical distance of the middle of the triangle from the centre in thirds of a row
			/** @type {number} */ dy = 3 * (y - centreY) + 1 + ((x + y + parity) & 1);

		switch (op) {
		case HexOp.flipX:
			result[0] = centreX - dx;
			result[1] = y;
			break;

		case HexOp.flipY:
			result[0] = x;
			result[1] = 2 * centreY - 1 - y;
			break;

		case HexOp.rotateCW:
			result[0] = centreX + (dx - dy) / 2;
			result[1] = centreY + Math.floor((3 * dx + dy) / 6);
			break;

		case HexOp.rotateCCW:
			result[0] = centreX + (dx + dy) / 2;
			result[1] = centreY + Math.floor((dy - 3 * dx) / 6);
			break;

		// the other flips are a rotation then a flip
		case HexOp.flip60:
		case HexOp.flip120:
			TriangleOp.transform(op === HexOp.flip60 ? HexOp.rotateCCW : HexOp.rotateCW, x, y, centreX, centreY, parity, result);
			TriangleOp.transform(HexOp.flipX, result[0], result[1], centreX, centreY, parity, result);
			break;

		case HexOp.flip30:
		case HexOp.flip150:
			TriangleOp.transform(op === HexOp.flip30 ? HexOp.rotateCW : HexOp.rotateCCW, x, y, centreX, centreY, parity, result);
			TriangleOp.transform(HexOp.flipY, result[0], result[1], centreX, centreY, parity, result);
			break;

		default:
			result[0] = x;
			result[1] = y;
		}
	};

	// get the corner to rotate about for a box of cells: the nearest to the middle of the box
	// the result is written to result[0] (x) and result[1] (y)
	TriangleOp.centre = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ parity, /** @type {Array<number>} */ result) {
		var	/** @type {number} */ midX = (leftX + rightX) / 2,
			/** @type {number} */ midY = (bottomY + topY + 1) / 2,
			/** @type {number} */ best = -1,
			/** @type {number} */ distance = 0,
			/** @type {number} */ x = 0,
			/** @type {number} */ y = 0;

		for (y = Math.floor(midY) - 1; y <= Math.ceil(midY) + 1; y += 1) {
			for (x = Math.floor(midX) - 1; x <= Math.ceil(midX) + 1; x += 1) {
				if (((x + y + parity) & 1) !== 0) {
					distance = (x - midX) * (x - midX) + 3 * (y - midY) * (y - midY);
					if (best === -1 || distance < best) {
						best = distance;
						result[0] = x;
						result[1] = y;
					}
				}
			}
		}
	};

	// get the line to flip about for the given sum of the first and last coordinates
	// if the middle is not on a line then alternate between the lines each side so flipping twice gives the original
	/** @returns {number} */
	TriangleOp.flipLine = function(/** @type {number} */ sum, /** @type {boolean} */ other) {
		var	/** @type {number} */ result = sum >> 1;

		if ((sum & 1) !== 0 && ((result & 1) === 0) !== other) {
			result += 1;
		}

		return result;
	};

	// cell mask for a selection or paste buffer that is not a whole rectangle (used for hexagonal and triangular editing)
	// coordinates are the same as the selection box, the centre is the fixed point for flips and rotations
	/**
	 * @constructor
	 */
	function SelectionMask(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {Uint8Array} */ cells, /** @type {number} */ centreX, /** @type {number} */ centreY) {
		/** @type {number} */ this.leftX = leftX;
		/** @type {number} */ this.bottomY = bottomY;
		/** @type {number} */ this.rightX = rightX;
		/** @type {number} */ this.topY = topY;
		/** @type {number} */ this.width = rightX - leftX + 1;
		/** @type {number} */ this.height = topY - bottomY + 1;
		/** @type {Uint8Array} */ this.cells = cells;
		/** @type {number} */ this.centreX = centreX;
		/** @type {number} */ this.centreY = centreY;
	}

	// check if a cell is in the mask
	/** @returns {boolean} */
	SelectionMask.prototype.contains = function(/** @type {number} */ x, /** @type {number} */ y) {
		x -= this.leftX;
		y -= this.bottomY;

		return x >= 0 && x < this.width && y >= 0 && y < this.height && this.cells[y * this.width + x] !== 0;
	};

	// check if the mask was made for the given box (which may have its corners in any order)
	/** @returns {boolean} */
	SelectionMask.prototype.matches = function(/** @type {BoundingBox} */ box) {
		return Math.min(box.leftX, box.rightX) === this.leftX && Math.max(box.leftX, box.rightX) === this.rightX &&
			Math.min(box.bottomY, box.topY) === this.bottomY && Math.max(box.bottomY, box.topY) === this.topY;
	};

	// return a copy of the mask moved by the given offset
	/** @returns {SelectionMask} */
	SelectionMask.prototype.translated = function(/** @type {number} */ dx, /** @type {number} */ dy) {
		return new SelectionMask(this.leftX + dx, this.bottomY + dy, this.rightX + dx, this.topY + dy, this.cells, this.centreX + dx, this.centreY + dy);
	};

	// return a copy of the mask cropped (or extended) to the given box
	/** @returns {SelectionMask} */
	SelectionMask.prototype.cropped = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY) {
		var	/** @type {number} */ width = rightX - leftX + 1,
			/** @type {Uint8Array} */ cells = new Uint8Array(width * (topY - bottomY + 1)),
			/** @type {number} */ x = 0,
			/** @type {number} */ y = 0;

		for (y = bottomY; y <= topY; y += 1) {
			for (x = leftX; x <= rightX; x += 1) {
				if (this.contains(x, y)) {
					cells[(y - bottomY) * width + (x - leftX)] = 1;
				}
			}
		}

		return new SelectionMask(leftX, bottomY, rightX, topY, cells, this.centreX, this.centreY);
	};

	// return a copy of the mask with only the cells inside the given box, and inside the given mask if there is one
	/** @returns {SelectionMask} */
	SelectionMask.prototype.within = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {SelectionMask} */ mask) {
		var	/** @type {number} */ minX = this.rightX + 1,
			/** @type {number} */ maxX = this.leftX - 1,
			/** @type {number} */ minY = this.topY + 1,
			/** @type {number} */ maxY = this.bottomY - 1,
			/** @type {number} */ x = 0,
			/** @type {number} */ y = 0,
			/** @type {SelectionMask} */ result = this.cropped(this.leftX, this.bottomY, this.rightX, this.topY);

		for (y = this.bottomY; y <= this.topY; y += 1) {
			for (x = this.leftX; x <= this.rightX; x += 1) {
				if (result.contains(x, y)) {
					if (x < leftX || x > rightX || y < bottomY || y > topY || (mask !== null && !mask.contains(x, y))) {
						result.cells[(y - this.bottomY) * this.width + (x - this.leftX)] = 0;
					} else {
						minX = Math.min(minX, x);
						maxX = Math.max(maxX, x);
						minY = Math.min(minY, y);
						maxY = Math.max(maxY, y);
					}
				}
			}
		}

		return result.cropped(minX, minY, maxX, maxY);
	};

	// check if every cell in the mask box is set
	/** @returns {boolean} */
	SelectionMask.prototype.isFull = function() {
		var	/** @type {number} */ i = 0;

		while (i < this.cells.length && this.cells[i] !== 0) {
			i += 1;
		}

		return i === this.cells.length;
	};

	// create a mask from a list of cell coordinates (x0, y0, x1, y1, ...)
	/** @returns {SelectionMask} */
	SelectionMask.fromCells = function(/** @type {Int32Array} */ coords, /** @type {number} */ count, /** @type {number} */ centreX, /** @type {number} */ centreY) {
		var	/** @type {number} */ leftX = coords[0],
			/** @type {number} */ rightX = coords[0],
			/** @type {number} */ bottomY = coords[1],
			/** @type {number} */ topY = coords[1],
			/** @type {number} */ i = 0,
			/** @type {number} */ width = 0,
			/** @type {Uint8Array} */ cells = null;

		for (i = 1; i < count; i += 1) {
			leftX = Math.min(leftX, coords[i << 1]);
			rightX = Math.max(rightX, coords[i << 1]);
			bottomY = Math.min(bottomY, coords[(i << 1) + 1]);
			topY = Math.max(topY, coords[(i << 1) + 1]);
		}

		width = rightX - leftX + 1;
		cells = new Uint8Array(width * (topY - bottomY + 1));
		for (i = 0; i < count; i += 1) {
			cells[(coords[(i << 1) + 1] - bottomY) * width + (coords[i << 1] - leftX)] = 1;
		}

		return new SelectionMask(leftX, bottomY, rightX, topY, cells, centreX, centreY);
	};

	// create a hexagonal selection mask covering a screen rectangle given by the first and last rows and the screen x range
	// screen x is in half cells (2x - y)
	// cells are included if their centre is within half a cell of the rectangle horizontally so rows alternate in width
	/** @returns {SelectionMask} */
	SelectionMask.hexScreenBox = function(/** @type {number} */ minS, /** @type {number} */ maxS, /** @type {number} */ bottomY, /** @type {number} */ topY) {
		var	/** @type {number} */ sMin = minS - 1,
			/** @type {number} */ sMax = maxS + 1,
			/** @type {number} */ leftX = Math.ceil((sMin + bottomY) / 2),
			/** @type {number} */ rightX = Math.floor((sMax + topY) / 2),
			/** @type {number} */ width = rightX - leftX + 1,
			/** @type {Uint8Array} */ cells = new Uint8Array(width * (topY - bottomY + 1)),
			/** @type {number} */ centreY = bottomY + ((topY - bottomY) >> 1),
			/** @type {number} */ x = 0,
			/** @type {number} */ y = 0;

		for (y = bottomY; y <= topY; y += 1) {
			for (x = Math.ceil((sMin + y) / 2); x <= Math.floor((sMax + y) / 2); x += 1) {
				cells[(y - bottomY) * width + (x - leftX)] = 1;
			}
		}

		return new SelectionMask(leftX, bottomY, rightX, topY, cells, Math.round(((sMin + sMax) / 2 + centreY) / 2), centreY);
	};

	// create a hexagonal selection mask covering the screen rectangle between two cells
	/** @returns {SelectionMask} */
	SelectionMask.hexRectangle = function(/** @type {number} */ ax, /** @type {number} */ ay, /** @type {number} */ bx, /** @type {number} */ by) {
		return SelectionMask.hexScreenBox(Math.min(2 * ax - ay, 2 * bx - by), Math.max(2 * ax - ay, 2 * bx - by), Math.min(ay, by), Math.max(ay, by));
	};

