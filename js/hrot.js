// LifeViewer HROT
// Implements HROT/LtL rules.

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

	// HROT object
	/**
	 * @constructor
	 */
	function HROT(/** @type {Allocator} */ allocator, /** @type {Life} */ engine, /** @type {PatternManager} */ manager) {
		// allocator
		/** @type {Allocator} */ this.allocator = allocator;

		// engine
		/** @type {Life} */ this.engine = engine;

		// pattern manager
		/** @type {PatternManager} */ this.manager = manager;

		// WASM shared buffer
		/** @type {Uint32Array} */ this.sharedBuffer = engine.sharedBuffer;

		// algorithm parameters
		/** @type {number} */ this.xrange = 1;
		/** @type {number} */ this.yrange = 1;
		/** @type {number} */ this.scount = 2;
		/** @type {Uint8Array} */ this.births = /** @type {!Uint8Array} */ (allocator.allocate(Type.Uint8, 0, "HROT.births", Controller.useWASM));
		/** @type {Uint8Array} */ this.survivals = /** @type {!Uint8Array} */ (allocator.allocate(Type.Uint8, 0, "HROT.survivals", Controller.useWASM));
		/** @type {Uint8Array} */ this.comboList = /** @type {!Uint8Array} */ (allocator.allocate(Type.Uint8, 0, "HROT.comboList", Controller.useWASM));
		/** @type {Uint8Array} */ this.altComboList = /** @type {!Uint8Array} */ (allocator.allocate(Type.Uint8, 0, "HROT.altComboList", Controller.useWASM));
		/** @type {Uint8Array} */ this.altBirths = /** @type {!Uint8Array} */ (allocator.allocate(Type.Uint8, 0, "HROT.altBirths", Controller.useWASM));
		/** @type {Uint8Array} */ this.altSurvivals = /** @type {!Uint8Array} */ (allocator.allocate(Type.Uint8, 0, "HROT.altSurvivals", Controller.useWASM));
		/** @type {number} */ this.type = manager.mooreHROT;

		// neighbourhood array for custom neighbourhoods (will be resized)
		/** @type {Array<Uint8Array>} */ this.neighbourhood = Array.matrix(Type.Uint8, 1, 1, 0, allocator, "HROT.neighbourhood", false);

		// neighbourhood list for custom neighbourhoods (will be resized)
		/** @type {Int16Array} */ this.neighbourList = /** @type {!Int16Array} */ (allocator.allocate(Type.Int16, 0, "HROT.neighbourList", Controller.useWASM));

		// neighbour count array (will be resized)
		/** @type {Array<Int32Array>} */ this.counts = Array.matrix(Type.Int32, 1, 1, 0, allocator, "HROT.counts", Controller.useWASM);

		// range width array (will be resized)
		/** @type {Uint32Array} */ this.widths = /** @type {!Uint32Array} */ (allocator.allocate(Type.Uint32, 0, "HROT.widths", Controller.useWASM));

		// used row array (will be resized)
		/** @type {Uint8Array} */ this.colUsed = /** @type {!Uint8Array} */ (allocator.allocate(Type.Uint8, 0, "HROT.colUsed", Controller.useWASM));

		// weighted neighbourhood array (will be resized)
		/** @type {Int8Array} */ this.weightedNeighbourhood = /** @type {!Int8Array} */ (allocator.allocate(Type.Int8, 0, "HROT.weightedNeighbourhood", Controller.useWASM));

		// weighted states array
		/** @type {Uint8Array} */ this.weightedStates = null;

		// corner and edge range
		/** @type {number} */ this.edgeRange = -1;
		/** @type {number} */ this.cornerRange = -1;

		// range threshold to use fast von Neumann algorithm (up to range 10 neighbours can be counted 4 cells at a time instead)
		/** @type {number} */ this.rangeVN = 10;

		// fast von Neumann algorithm parameters
		/** @type {number} */ this.nrows = 0;
		/** @type {number} */ this.ncols = 0;
		/** @type {number} */ this.ccht = 0;
		/** @type {number} */ this.halfccwd = 0;

		// whether alternate rule defined
		/** @type {boolean} */ this.altSpecified = false;

		// custom neighbourhood string
		/** @type {string} */ this.customNeighbourhood = "";

		// number of cells in custom neighbourhood
		/** @type {number} */ this.customNeighbourCount = -1;

		// whether rule is triangular
		/** @type {boolean} */ this.isTriangular = false;

		// random number generation
		/** @type {Random} */ this.myRand = new Random();

		// initialize random generator
		this.myRand.init(Date.now().toString());

		// random chances of births, survivals and immunity based on neighbour count
		// births: if rule determines birth then what chance this actually happens
		// survivals: if rule determines survival then what chance this actually happens
		// immunity: if rule determines cell should not survive then what chance it gets immunity
		/** @type {Float32Array} */ this.birthChances = /** @type {!Float32Array} */ (allocator.allocate(Type.Float32, 0, "HROT.birthChances", false));
		/** @type {Float32Array} */ this.survivalChances = /** @type {!Float32Array} */ (allocator.allocate(Type.Float32, 0, "HROT.suvivalChances", false));
		/** @type {Float32Array} */ this.immunityChances = /** @type {!Float32Array} */ (allocator.allocate(Type.Float32, 0, "HROT.immunityChances", false));

		// whether to use random chances
		/** @type {boolean} */ this.useRandom = false;

		// random chance births (or -1 if not used)
		/** @type {number} */ this.useRandomBirths = -1;

		// random chance survivals (or -1 if not used)
		/** @type {number} */ this.useRandomSurvivals = -1;

		// random chance immunity (or -1 if not used)
		/** @type {number} */ this.useRandomImmunities = -1;

		// neighbour counts for one row of cells (will be resized)
		/** @type {Int32Array} */ this.rowCounts = new Int32Array(0);

		// lookups for updating rows of cells with more than 2 states
		/** @type {Uint8Array} */ this.rowShift = new Uint8Array(256);
		/** @type {Uint8Array} */ this.rowNext = new Uint8Array(512);

		// statistics for updating rows of cells
		/** @type {number} */ this.rowPopulation = 0;
		/** @type {number} */ this.rowBirths = 0;
		/** @type {number} */ this.rowDeaths = 0;

		// bounding box of alive and history cells
		/** @type {number} */ this.rowMinX = 0;
		/** @type {number} */ this.rowMaxX = 0;
		/** @type {number} */ this.rowMinY = 0;
		/** @type {number} */ this.rowMaxY = 0;

		// bounding box of alive cells
		/** @type {number} */ this.rowMinX1 = 0;
		/** @type {number} */ this.rowMaxX1 = 0;
		/** @type {number} */ this.rowMinY1 = 0;
		/** @type {number} */ this.rowMaxY1 = 0;

		// plan for counting neighbours 4 cells at a time: which different row of cells to use for each row of the neighbourhood,
		// and how to create each different row (from another one, or -1 for none, by adding and subtracting cells)
		/** @type {string} */ this.countPlanKey = "";
		/** @type {boolean} */ this.countPlanValid = false;
		/** @type {Array<number>} */ this.countPlanRows = [];
		/** @type {Array<number>} */ this.countPlanBase = [];
		/** @type {Array<Array<number>>} */ this.countPlanCells = [];
		/** @type {Array<Array<number>>} */ this.countPlanWeights = [];
		/** @type {number} */ this.countPlanBias = 0;

		// rows used when counting neighbours 4 cells at a time
		/** @type {number} */ this.countPad = 0;
		/** @type {Uint32Array} */ this.countCells = null;
		/** @type {Uint32Array} */ this.countSums = null;
		/** @type {Array<Uint32Array>} */ this.countWindows = [];
		/** @type {Uint8Array} */ this.countSlotUsed = new Uint8Array(0);
	}

	// set random seed
	HROT.prototype.setRandomSeed = function(/** @type {string} */ seed) {
		var	/** @type {number} */ i = 0;

		// initialize random number generator
		this.myRand.init(seed);

		// create birth chances
		this.birthChances = /** @type {!Float32Array} */ (this.allocator.allocate(Type.Float32, this.births.length, "HROT.birthChances", false));
		for (i = 0; i < this.births.length; i += 1) {
			if (this.useRandomBirths <= -1) {
				this.birthChances[i] = this.myRand.random();
			} else {
				// chance of birth actually happening: 0% never, 100% always
				// must be > than this value to be born
				this.birthChances[i] = (100 - this.useRandomBirths) / 100;
			}
		}

		// create survival chances
		this.survivalChances = /** @type {!Float32Array} */ (this.allocator.allocate(Type.Float32, this.survivals.length, "HROT.suvivalChances", false));
		for (i = 0; i < this.survivals.length; i += 1) {
			if (this.useRandomSurvivals <= -1) {
				this.survivalChances[i] = this.myRand.random();
			} else {
				// chance of survival actually happening: 0% never, 100% always
				// must be > than this value to survive
				this.survivalChances[i] = (100 - this.useRandomSurvivals) / 100;
			}
		}

		// create immunity chances
		this.immunityChances = /** @type {!Float32Array} */ (this.allocator.allocate(Type.Float32, this.survivals.length, "HROT.immunityChances", false));
		for (i = 0; i < this.survivals.length; i += 1) {
			if (this.useRandomImmunities === -1) {
				this.immunityChances[i] = 1;
			} else {
				if (this.useRandomImmunities === -2) {
					this.immunityChances[i] = this.myRand.random();
				} else {
					// chance of immunity: 0% never, 100% always
					// must be > than this value to be immune
					this.immunityChances[i] = (100 - this.useRandomImmunities) / 100;
				}
			}
		}
		// use the same random chance for all births
		this.birthChances.fill(this.birthChances[0]);

		// use the same random chance for all survivals
		this.survivalChances.fill(this.survivalChances[0]);

		// use the same random chance for all immunities
		this.immunityChances.fill(this.immunityChances[0]);
	};

	// resize counts array
	HROT.prototype.resize = function(/** @type {number} */ width, /** @type {number} */ height) {
		// release the current arrays (they are only used while computing a generation so don't need copying)
		this.allocator.releaseMatrix(this.counts);
		this.allocator.release(this.colUsed);

		// resize counts array
		this.counts = Array.matrix(Type.Int32, height, width, 0, this.allocator, "HROT.counts", Controller.useWASM);
		this.rowCounts = new Int32Array(width);
		this.colUsed = /** @type {!Uint8Array} */ (this.allocator.allocate(Type.Uint8, width, "HROT.colUsed", Controller.useWASM));
	};

	// allocate a combined birth and survival lookup
	// neighbourhoods with negative weights can have negative counts, which never match, so the entries before the start of the
	// returned array are 0 (the WASM functions don't check for negative counts before using the lookup)
	/** @returns {Uint8Array} */
	HROT.prototype.allocateComboList = function(/** @type {number} */ length, /** @type {Array<number>} */ weights, /** @type {Array<number>} */ stateWeights, /** @type {string} */ name) {
		var	/** @type {number} */ i = 0,
			/** @type {number} */ maxStateWeight = 1,
			/** @type {number} */ negative = 0;

		if (weights) {
			// find the lowest count
			for (i = 0; i < weights.length; i += 1) {
				if (weights[i] < 0) {
					negative -= weights[i];
				}
			}

			if (stateWeights) {
				for (i = 0; i < stateWeights.length; i += 1) {
					maxStateWeight = Math.max(maxStateWeight, stateWeights[i]);
				}
			}
			negative *= maxStateWeight;
		}

		return /** @type {!Uint8Array} */ (this.allocator.allocate(Type.Uint8, length + negative, name, Controller.useWASM)).subarray(negative);
	};

	// set type and range
	HROT.prototype.setTypeAndRange = function(/** @type {number} */ type, /** @type {number} */ range, /** @type {string} */ customNeighbourhood, /** @type {number} */ neighbourCount, /** @type {boolean} */ isTriangular, /** @type {Array<number>} */ weightedNeighbourhood, /** @type {Array<number>} */ weightedStates, /** @type {number} */ cornerRange, /** @type {number} */ edgeRange) {
		// compute widest width
		var	/** @const {number} */ width = range * 2 + 1,
			/** @const {number} */ wm1 = width - 1,
			/** @const {number} */ r2 = range * range,
			/** @const {number} */ r2plus = r2 + range,
			/** @type {number} */ i = 0,
			/** @type {number} */ j = 0,
			/** @type {number} */ k = 0,
			/** @type {number} */ l = 0,
			/** @type {number} */ w = 0,
			/** @type {number} */ item = 0,
			/** @type {number} */ count = 0,
			/** @type {number} */ total = 0,
			/** @type {number} */ numInRow = 0,
			/** @type {number} */ middleK = customNeighbourhood.length >> 1,
			/** @type {Uint8Array} */ row,
			/** @const {string} */ hexDigits = "0123456789abcdef",
			/** @type {Uint32Array} */ neighbourCache = null,
			/** @type {Uint16Array} */ rowCount = null;

		// save type and range and allocate widths array
		this.type = type;
		this.yrange = range;
		this.xrange = (isTriangular && !(type === this.manager.customHROT || type === this.manager.weightedHROT)) ? range + range : range;
		this.widths = /** @type {!Uint32Array} */ (this.allocator.allocate(Type.Uint32, width, "HROT.widths", Controller.useWASM));
		this.customNeighbourhood = customNeighbourhood;
		this.customNeighbourCount = neighbourCount;
		this.isTriangular = isTriangular;
		this.cornerRange = cornerRange;
		this.edgeRange = edgeRange;

		// copy the weighted neighbourhood if specified
		if (weightedNeighbourhood) {
			this.weightedNeighbourhood = /** @type {!Int8Array} */ (this.allocator.allocate(Type.Int8, weightedNeighbourhood.length, "HROT.weightedNeighbourhood", Controller.useWASM));
			for (i = 0; i < weightedNeighbourhood.length; i += 1) {
				this.weightedNeighbourhood[i] = weightedNeighbourhood[i];
			}
		} else {
			this.weightedNeighbourhood = null;
		}

		// copy the weighted states if specified
		if (weightedStates) {
			if (weightedStates.length > 0) {
				// the array is padded with the dead state's weight so any history colour can be looked up (see createStateWeights)
				this.weightedStates = /** @type {!Uint8Array} */ (this.allocator.allocate(Type.Uint8, 257, "HROT.weightedStates", Controller.useWASM));
				this.weightedStates.fill(weightedStates[0]);
				for (i = 0; i < weightedStates.length; i += 1) {
					this.weightedStates[i] = weightedStates[i];
				}
			} else {
				this.weightedStates = null;
			}
		} else {
			this.weightedStates = null;
		}

		// create the widths array based on the neighborhood type
		switch(type) {
			case this.manager.mooreHROT:
			// Moore is a square
			for (i = 0; i < width; i += 1) {
				this.widths[i] = range;
			}
			break;

			// von Neumann is a diamond
			case this.manager.vonNeumannHROT:
			for (i = 0; i < range; i += 1) {
				this.widths[i] = i;
				this.widths[width - i - 1] = i;
			}
			this.widths[i] = range;
			break;

			// circular is a circle
			case this.manager.circularHROT:
			for (i = -range; i <= range; i += 1) {
				w = 0;
				while ((w + 1) * (w + 1) + (i * i) <= r2plus) {
					w += 1;
				}
				this.widths[i + range] = w;
			}
			break;

			// l2 is euclidean distance
			case this.manager.l2HROT:
			for (i = -range; i <= range; i += 1) {
				w = 0;
				while ((w + 1) * (w + 1) + (i * i) <= r2) {
					w += 1;
				}
				this.widths[i + range] = w;
			}
			break;

			// @ is custom neighbourhood
			case this.manager.customHROT:
			// resize and populate the array
			this.neighbourhood = Array.matrix(Type.Uint8, width, width, 0, this.allocator, "HROT.neighbourhood", false);
			rowCount = new Uint16Array(width);
			k = 0;
			j = 0;
			i = 0;
			w = 0;
			count = 0;
			numInRow = 0;
			item = 0;
			row = this.neighbourhood[wm1 - j];
			while (j < width) {
				// get next 4 bits
				w = hexDigits.indexOf(customNeighbourhood[k]);
				if (k === middleK) {
					row[wm1 - i] = 1;
					i += 1;
					count += 1;
					numInRow += 1;
				}
				k += 1;

				// set neighbourhood
				for (l = 3; l >=0; l -= 1) {
					if ((w & (1 << l)) !== 0) {
						row[wm1 - i] = 1;
						count += 1;
						numInRow += 1;
					}
					i += 1;
					if (i === width) {
						rowCount[wm1 - item] = numInRow;
						numInRow = 0;
						item += 1;
						i = 0;
						j += 1;
						if (j < width) {
							row = this.neighbourhood[wm1 - j];
						}
					}
				}
			}

			// allocate the neighbour cache
			neighbourCache = new Uint32Array(count);

			// populate the list from the array
			count = 0;
			for (j = 0; j < width; j += 1) {
				row = this.neighbourhood[j];
				for (i = 0; i < width; i += 1) {
					if (row[i] > 0) {
						neighbourCache[count] = (j << 16) | i;
						count += 1;
					}
				}
			}

			// allocate the neighbour list
			total = 0;
			for (i = 0; i < rowCount.length; i += 1) {
				// number of items in the row plus the count plus the row number
				if (rowCount[i] > 0) {
					total += rowCount[i] + 2;
				}
			}
			this.neighbourList = /** @type {!Int16Array} */ (this.allocator.allocate(Type.Int16, total, "HROT.neighbourList", Controller.useWASM));

			// populate the list from each row in the cache
			k = 0;
			count = 0;
			for (i = 0; i < rowCount.length; i += 1) {
				// get the row
				if (rowCount[i] > 0) {
					item = neighbourCache[k];
					this.neighbourList[count] = range - (item >> 16);
					this.neighbourList[count + 1] = rowCount[i];
					count += 2;
					for (j = 0; j < rowCount[i]; j += 1) {
						this.neighbourList[count + j]  = range - (neighbourCache[k] & 65535);
						k += 1;
					}
					count += rowCount[i];
				}
			}

			break;
		}
	};

	// get the count for von Neumann
	/** @returns {number} */
	HROT.prototype.getCount2 = function(/** @type {number} */ i, /** @type {number} */ j, /** @type {Int32Array} */ countRow) {
		if (i < 0 || i + j < 0 || j - i >= this.ncols) {
			return 0;
		}
		if (j < 0 && i + j < this.ccht) {
			return this.counts[i + j][0];
		}
		if (j >= this.ncols && j-i >= this.ncols - this.ccht) {
			return this.counts[i + this.ncols - 1 - j][this.ncols - 1];
		}
		if (i < this.ccht) {
			return countRow[j];
		}
		if ((i - this.ccht + 1) + j <= this.halfccwd) {
			return this.counts[this.ccht - 1][i - this.ccht + 1 + j];
		}
		if (j - (i - this.ccht + 1) >= this.halfccwd) {
			return this.counts[this.ccht - 1][j - (i - this.ccht + 1)];
		}
		return this.counts[this.ccht - 1][this.halfccwd + ((i + j + this.ccht + this.halfccwd + 1) % 2)];
	};

	// get the count for von Neumann
	/** @returns {number} */
	HROT.prototype.getCount = function(/** @type {number} */ i, /** @type {number} */ j) {
		if (i < 0 || i + j < 0 || j - i >= this.ncols) {
			return 0;
		}
		if (j < 0 && i + j < this.ccht) {
			return this.counts[i + j][0];
		}
		if (j >= this.ncols && j-i >= this.ncols - this.ccht) {
			return this.counts[i + this.ncols - 1 - j][this.ncols - 1];
		}
		if (i < this.ccht) {
			return this.counts[i][j];
		}
		if ((i - this.ccht + 1) + j <= this.halfccwd) {
			return this.counts[this.ccht - 1][i - this.ccht + 1 + j];
		}
		if (j - (i - this.ccht + 1) >= this.halfccwd) {
			return this.counts[this.ccht - 1][j - (i - this.ccht + 1)];
		}
		return this.counts[this.ccht - 1][this.halfccwd + ((i + j + this.ccht + this.halfccwd + 1) % 2)];
	};

	// wrap the grid for HROT torus
	HROT.prototype.wrapTorusHROT = function(/** @type {number} */ lx, /** @type {number} */ by, /** @type {number} */ rx, /** @type {number} */ ty) {
		var	/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid,
			/** @type {Uint8Array} */ sourceRow = null,
			/** @type {Uint8Array} */ destRow = null,
			/** @const {number} */ xrange = this.xrange,
			/** @const {number} */ yrange = this.yrange,
			/** @type {number} */ y = 0;

		// copy the bottom rows to the top border
		for (y = 0; y < yrange; y += 1) {
			sourceRow = colourGrid[by + y];
			destRow = colourGrid[ty + y + 1];
			destRow.set(sourceRow.subarray(lx, rx + 1), lx);
		}

		// copy the top rows to the bottom border
		for (y = 0; y < yrange; y += 1) {
			sourceRow = colourGrid[ty - y];
			destRow = colourGrid[by - y - 1];
			destRow.set(sourceRow.subarray(lx, rx + 1), lx);
		}

		// copy the left columns to the right border
		// and the right columns to the left border
		for (y = by; y <= ty; y += 1) {
			sourceRow = colourGrid[y];
			sourceRow.copyWithin(rx + 1, lx, lx + xrange + 1);
			sourceRow.copyWithin(lx - xrange - 1, rx - xrange, rx + 1);
		}

		// copy bottom left cells to top right border
		// and bottom right cells to top left border
		for (y = 0; y < yrange; y += 1) {
			sourceRow = colourGrid[by + y];
			destRow = colourGrid[ty + y + 1];
			destRow.set(sourceRow.subarray(lx, lx + xrange + 1), rx + 1);
			destRow.set(sourceRow.subarray(rx - xrange, rx + 1), lx - xrange - 1);
		}

		// copy top left cells to bottom right border
		// and top right cells to bottom left border
		for (y = 0; y < yrange; y += 1) {
			sourceRow = colourGrid[ty - y];
			destRow = colourGrid[by - y - 1];
			destRow.set(sourceRow.subarray(lx, lx + xrange + 1), rx + 1);
			destRow.set(sourceRow.subarray(rx - xrange, rx + 1), lx - xrange - 1);
		}
	};

	// clear the outside the bounded grid
	HROT.prototype.clearHROTOutside = function(/** @type {number} */ lx, /** @type {number} */ by, /** @type {number} */ rx, /** @type {number} */ ty) {
		var	/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid,
			/** @type {Uint8Array} */ destRow = null,
			/** @const {number} */ xrange = this.xrange,
			/** @const {number} */ yrange = this.yrange,
			/** @type {number} */ y = 0;

		// clear the top border
		for (y = 0; y < yrange; y += 1) {
			colourGrid[ty + y + 1].fill(0, lx, rx + 1);
		}

		// clear the bottom border
		for (y = 0; y < yrange; y += 1) {
			colourGrid[by - y - 1].fill(0, lx, rx + 1);
		}

		// clear the left and right columns
		for (y = by; y <= ty; y += 1) {
			destRow = colourGrid[y];
			destRow.fill(0, rx + 1, rx + xrange + 2);
			destRow.fill(0, lx - xrange - 1, lx);
		}

		// clear top right border
		// and top left border
		for (y = 0; y < yrange; y += 1) {
			destRow = colourGrid[ty + y + 1];
			destRow.fill(0, rx + 1, rx + xrange + 2);
			destRow.fill(0, lx - xrange - 1, lx);
		}

		// clear bottom right border
		// and bottom left border
		for (y = 0; y < yrange; y += 1) {
			destRow = colourGrid[by - y - 1];
			destRow.fill(0, rx + 1, rx + xrange + 2);
			destRow.fill(0, lx - xrange - 1, lx);
		}
	};

	// update the life grid region using computed counts (non-deterministic version)
	HROT.prototype.updateGridFromCountsHROTRandom = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {boolean} */ useAlternate) {
		var	/** @type {number} */ x = 0,
			/** @type {number} */ y = 0,
			/** @type {number} */ population = 0,
			/** @type {number} */ births = 0,
			/** @type {number} */ deaths = 0,
			/** @type {number} */ state = 0,
			/** @type {number} */ count = 0,
			/** @type {boolean} */ rowAlive = false,
			/** @type {boolean} */ liveRowAlive = false,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid,
			/** @type {Array<Uint16Array>} */ colourTileHistoryGrid = this.engine.colourTileHistoryGrid,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint16Array} */ colourTileRow = null,
			// bounding box for any cell
			/** @type {number} */ minX = this.engine.width,
			/** @type {number} */ maxX = 0,
			/** @type {number} */ minY = this.engine.height,
			/** @type {number} */ maxY = 0,
			// bounding box for alive cells (used for fit zoom)
			/** @type {number} */ minX1 = minX,
			/** @type {number} */ maxX1 = maxX,
			/** @type {number} */ minY1 = minY,
			/** @type {number} */ maxY1 = maxY,
			/** @type {BoundingBox} */ zoomBox = this.engine.zoomBox,
			/** @type {BoundingBox} */ HROTBox = this.engine.HROTBox,
			/** @const {number} */ xrange = this.xrange,
			/** @const {number} */ yrange = this.yrange,
			/** @type {Uint8Array} */ birthList = useAlternate ? this.altBirths : this.births,
			/** @type {Uint8Array} */ survivalList = useAlternate ? this.altSurvivals : this.survivals,
			/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @const {number} */ maxGeneration = this.scount - 1,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @const {number} */ deadMin = LifeConstants.deadMin,
			/** @type {number} */ aliveIndex = 0,
			/** @type {Uint16Array} */ colourLookup = this.engine.colourLookup16,
			/** @type {Random} */ myRand = this.myRand,
			/** @type {Float32Array} */ birthChances = this.birthChances,
			/** @type {Float32Array} */ survivalChances = this.survivalChances,
			/** @type {Float32Array} */ immunityChances = this.immunityChances,

			// maximum generations state
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,

			// maximum dead state number
			/** @const {number} */ deadState = this.engine.historyStates,

			// minimum dead state number
			/** @const {number} */ minDeadState = (this.engine.historyStates > 0 ? 1 : 0);

		// compute next generation
		population = 0;
		births = 0;
		deaths = 0;
		if (maxGeneration === 1) {
			// 2 state version
			for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
				colourRow = colourGrid[y];
				countRow = counts[y];
				colourTileRow = colourTileHistoryGrid[y >> 4];
				rowAlive = false;
				liveRowAlive = false;
				for (x = leftX - xrange; x <= rightX + xrange; x += 1) {
					state = colourRow[x];
					count = countRow[x];
					aliveIndex = 0;
					if (state < aliveStart) {
						// this cell is dead
						if (count >= 0 && birthList[count] === 255) {
							if (myRand.random() >= birthChances[count]) {
								// new cell is born
								births += 1;
								aliveIndex = 128;
							}
						}
					} else {
						// this cell is alive
						if (count < 0 || survivalList[count] === 0) {
							// check for immunity
							if (myRand.random() >= immunityChances[count]) {
								// this cell survives
								aliveIndex = 128;
							} else {
								deaths += 1;
							}
						} else {
							// cell survives
							if (myRand.random() >= survivalChances[count]) {
								// this cell survives
								aliveIndex = 128;
							} else {
								// cell dies
								deaths += 1;
							}
						}
					}

					state = colourLookup[state + aliveIndex];
					colourRow[x] = state;

					// update bounding box columns
					if (state > deadMin) {
						rowAlive = true;
						colourTileRow[x >> 8] |= (1 << (~(x >> 4) & 15));
						if (x < minX) {
							minX = x;
						}
						if (x > maxX) {
							maxX = x;
						}
						if (state >= aliveStart) {
							population += 1;
							if (x < minX1) {
								minX1 = x;
							}
							if (x > maxX1) {
								maxX1 = x;
							}
							liveRowAlive = true;
						}
					}
				}
				if (rowAlive) {
					// if there was an alive or history cell in the row then update bounding box rows
					if (y < minY) {
						minY = y;
					}
					if (y > maxY) {
						maxY = y;
					}
				}
				if (liveRowAlive) {
					// if something was alive in the row then update bounding box rows
					if (y < minY1) {
						minY1 = y;
					}
					if (y > maxY1) {
						maxY1 = y;
					}
				}
			}
		} else {
			// >2 state version
			for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
				colourRow = colourGrid[y];
				countRow = counts[y];
				colourTileRow = colourTileHistoryGrid[y >> 4];
				rowAlive = false;
				liveRowAlive = false;
				for (x = leftX - xrange; x <= rightX + xrange; x += 1) {
					state = colourRow[x];
					count = countRow[x];
					if (state <= deadState) {
						// this cell is dead
						if (count >= 0 && birthList[count] === 255) {
							if (myRand.random() >= birthChances[count]) {
								// new cell is born
								state = maxGenState;
								births += 1;
							} else {
								if (state > minDeadState) {
									state -= 1;
								}
							}
						} else {
							if (state > minDeadState) {
								state -= 1;
							}
						}
					} else if (state === maxGenState) {
						// this cell is alive
						if (count < 0 || survivalList[count] === 0) {
							// check for immunity
							if (myRand.random() >= this.immunityChances[(count < 0 ? 0 : count)]) {
								// cell is immune
							} else {
								// cell decays by one state
								state -= 1;
								deaths += 1;
							}
						} else {
							// cell survives
							if (myRand.random() >= this.survivalChances[count < 0 ? 0 : count]) {
								// cell survives
							} else {
								// cell decays by one state
								state -= 1;
								deaths += 1;
							}
						}
					} else {
						// this cell will eventually die
						if (state > minDeadState) {
							state -= 1;
						}
					}

					colourRow[x] = state;

					// update bounding box columns
					if (state > minDeadState) {
						rowAlive = true;
						colourTileRow[x >> 8] |= (1 << (~(x >> 4) & 15));
						if (x < minX) {
							minX = x;
						}
						if (x > maxX) {
							maxX = x;
						}
						if (state === maxGenState) {
							population += 1;
						}
						if (state > deadState) {
							if (x < minX1) {
								minX1 = x;
							}
							if (x > maxX1) {
								maxX1 = x;
							}
							liveRowAlive = true;
						}
					}
				}
				if (rowAlive) {
					// if there was an alive or history cell in the row then update bounding box rows
					if (y < minY) {
						minY = y;
					}
					if (y > maxY) {
						maxY = y;
					}
				}
				// if something was alive in the row then update bounding box rows
				if (liveRowAlive) {
					if (y < minY1) {
						minY1 = y;
					}
					if (y > maxY1) {
						maxY1 = y;
					}
				}
			}
		}

		// save population and bounding box
		this.engine.population = population;
		this.engine.births = births;
		this.engine.deaths = deaths;

		// don't update bounding box if zero population
		if (population > 0) {
			zoomBox.leftX = minX;
			zoomBox.rightX = maxX;
			zoomBox.bottomY = minY;
			zoomBox.topY = maxY;
			HROTBox.leftX = minX1;
			HROTBox.rightX = maxX1;
			HROTBox.bottomY = minY1;
			HROTBox.topY = maxY1;
		}
	};

	// find the bounding box of the row just updated
	// only cells outside the current bounding box need checking
	HROT.prototype.updateRowBounds = function(/** @type {Uint8Array} */ colourRow, /** @type {number} */ y, /** @type {number} */ from, /** @type {number} */ to, /** @type {number} */ anyMin, /** @type {number} */ liveMin, /** @type {boolean} */ rowAlive) {
		var	/** @type {number} */ x = from,
			/** @type {number} */ limit = 0;

		if (rowAlive) {
			// check for alive or history cells
			if (y < this.rowMinY) {
				this.rowMinY = y;
			}
			if (y > this.rowMaxY) {
				this.rowMaxY = y;
			}
			limit = Math.min(this.rowMinX, to + 1);
			while (x < limit && colourRow[x] < anyMin) {
				x += 1;
			}
			if (x < limit) {
				this.rowMinX = x;
			}
			x = to;
			limit = Math.max(this.rowMaxX, from - 1);
			while (x > limit && colourRow[x] < anyMin) {
				x -= 1;
			}
			if (x > limit) {
				this.rowMaxX = x;
			}

			// check for alive cells
			x = from;
			if (y < this.rowMinY1 || y > this.rowMaxY1) {
				// check the whole row since it is not known to have any alive cells
				while (x <= to && colourRow[x] < liveMin) {
					x += 1;
				}
				if (x <= to) {
					if (y < this.rowMinY1) {
						this.rowMinY1 = y;
					}
					if (y > this.rowMaxY1) {
						this.rowMaxY1 = y;
					}
				}
			}
			limit = Math.min(this.rowMinX1, to + 1);
			while (x < limit && colourRow[x] < liveMin) {
				x += 1;
			}
			if (x < limit) {
				this.rowMinX1 = x;
			}
			x = to;
			limit = Math.max(this.rowMaxX1, from - 1);
			while (x > limit && colourRow[x] < liveMin) {
				x -= 1;
			}
			if (x > limit) {
				this.rowMaxX1 = x;
			}
		}
	};

	// check whether a tile row (16 cells starting at the given cell) has no cells and no neighbours
	/** @returns {boolean} */
	HROT.prototype.isTileRowEmpty = function(/** @type {Uint32Array} */ colourRow32, /** @type {Int32Array} */ countRow, /** @type {number} */ x, /** @type {number} */ offset, /** @type {number} */ mask) {
		var	/** @const {number} */ i = x >> 2,
			/** @const {number} */ n = x + offset;

		return ((colourRow32[i] | colourRow32[i + 1] | colourRow32[i + 2] | colourRow32[i + 3]) & mask) === 0 &&
			(countRow[n] | countRow[n + 1] | countRow[n + 2] | countRow[n + 3] | countRow[n + 4] | countRow[n + 5] | countRow[n + 6] | countRow[n + 7] |
			countRow[n + 8] | countRow[n + 9] | countRow[n + 10] | countRow[n + 11] | countRow[n + 12] | countRow[n + 13] | countRow[n + 14] | countRow[n + 15]) === 0;
	};

	// update a row of 2-state cells from the neighbour count of each cell
	// there are no branches that depend on the cells since they are too random for the processor to predict
	HROT.prototype.updateRow2 = function(/** @type {number} */ y, /** @type {Int32Array} */ countRow, /** @type {number} */ offset, /** @type {number} */ from, /** @type {number} */ to, /** @type {Uint8Array} */ comboList) {
		var	/** @type {Uint8Array} */ colourRow = this.engine.colourGrid[y],
			/** @type {Uint32Array} */ colourRow32 = this.engine.colourGrid32[y],
			/** @type {Uint16Array} */ colourTileRow = this.engine.colourTileHistoryGrid[y >> 4],
			/** @type {Uint16Array} */ colourLookup = this.engine.colourLookup16,
			/** @const {number} */ deadMax = 127 - LifeConstants.deadMin,

			// tile rows with no cells and no neighbours can be skipped if they do not change (the oldest history cells do not)
			/** @const {boolean} */ canSkip = (comboList[0] & 2) === 0 && colourLookup[0] === 0 && colourLookup[1] === 1,
			/** @type {number} */ x = from,
			/** @type {number} */ end = 0,
			/** @type {number} */ state = 0,
			/** @type {number} */ wasAlive = 0,
			/** @type {number} */ alive = 0,
			/** @type {number} */ used = 0,
			/** @type {number} */ population = 0,
			/** @type {number} */ previous = 0,
			/** @type {number} */ births = 0,
			/** @type {boolean} */ rowAlive = false;

		while (x <= to) {
			// process the part of the row in the next tile
			end = Math.min(x | 15, to);
			used = 0;
			if (canSkip && end - x === 15 && this.isTileRowEmpty(colourRow32, countRow, x, offset, 0xfefefefe)) {
				x = end + 1;
			}
			while (x <= end) {
				state = colourRow[x];

				// alive cells have bit 6 set
				wasAlive = state >> 6;

				// bit 0 is survival and bit 1 is birth
				alive = (comboList[countRow[x + offset]] >> (1 - wasAlive)) & 1;
				population += alive;
				previous += wasAlive;
				births += alive & (1 - wasAlive);
				state = colourLookup[state + (alive << 7)];
				colourRow[x] = state;
				used |= state + deadMax;
				x += 1;
			}
			if ((used & 128) !== 0) {
				rowAlive = true;
				colourTileRow[end >> 8] |= (1 << (~(end >> 4) & 15));
			}
		}
		this.rowPopulation += population;
		this.rowBirths += births;
		this.rowDeaths += previous + births - population;
		this.updateRowBounds(colourRow, y, from, to, LifeConstants.deadMin + 1, LifeConstants.aliveStart, rowAlive);
	};

	// create the lookups used to update rows of cells with more than 2 states
	HROT.prototype.createRowLookups = function(/** @type {number} */ maxGenState, /** @type {number} */ deadState, /** @type {number} */ minDeadState) {
		var	/** @type {number} */ i = 0;

		for (i = 0; i < 256; i += 1) {
			// how far to shift the birth and survival bits: 0 for alive cells (survival), 1 for dead cells (birth), 2 for dying cells (neither)
			this.rowShift[i] = (i <= deadState) ? 1 : (i === maxGenState ? 0 : 2);

			// next state when cell is not born and does not survive, then when it is or does
			this.rowNext[i] = (i > minDeadState) ? i - 1 : i;
			this.rowNext[i + 256] = maxGenState;
		}
	};

	// update a row of cells with more than 2 states from the neighbour count of each cell
	HROT.prototype.updateRowN = function(/** @type {number} */ y, /** @type {Int32Array} */ countRow, /** @type {number} */ offset, /** @type {number} */ from, /** @type {number} */ to, /** @type {Uint8Array} */ comboList, /** @type {number} */ deadState, /** @type {number} */ minDeadState) {
		var	/** @type {Uint8Array} */ colourRow = this.engine.colourGrid[y],
			/** @type {Uint32Array} */ colourRow32 = this.engine.colourGrid32[y],
			/** @type {Uint16Array} */ colourTileRow = this.engine.colourTileHistoryGrid[y >> 4],
			/** @type {Uint8Array} */ rowShift = this.rowShift,
			/** @type {Uint8Array} */ rowNext = this.rowNext,
			/** @const {number} */ deadMax = 255 - minDeadState,

			// tile rows with no cells and no neighbours can be skipped if they do not change (the oldest history cells do not)
			/** @const {boolean} */ canSkip = (comboList[0] & 2) === 0,
			/** @const {number} */ mask = (minDeadState === 0 ? 0xffffffff : 0xfefefefe) | 0,
			/** @type {number} */ x = from,
			/** @type {number} */ end = 0,
			/** @type {number} */ state = 0,
			/** @type {number} */ shift = 0,
			/** @type {number} */ alive = 0,
			/** @type {number} */ used = 0,
			/** @type {number} */ population = 0,
			/** @type {number} */ births = 0,
			/** @type {number} */ previous = 0,
			/** @type {boolean} */ rowAlive = false;

		while (x <= to) {
			// process the part of the row in the next tile
			end = Math.min(x | 15, to);
			used = 0;
			if (canSkip && end - x === 15 && this.isTileRowEmpty(colourRow32, countRow, x, offset, mask)) {
				x = end + 1;
			}
			while (x <= end) {
				state = colourRow[x];
				shift = rowShift[state];
				alive = (comboList[countRow[x + offset]] >> shift) & 1;
				population += alive;
				births += alive & shift;
				previous += (2 - shift) >> 1;
				state = rowNext[state + (alive << 8)];
				colourRow[x] = state;
				used |= state + deadMax;
				x += 1;
			}
			if ((used & 256) !== 0) {
				rowAlive = true;
				colourTileRow[end >> 8] |= (1 << (~(end >> 4) & 15));
			}
		}
		this.rowPopulation += population;
		this.rowBirths += births;
		this.rowDeaths += previous + births - population;
		this.updateRowBounds(colourRow, y, from, to, minDeadState + 1, deadState + 1, rowAlive);
	};

	// reset the statistics for updating rows of cells
	HROT.prototype.resetRowStats = function() {
		this.rowPopulation = 0;
		this.rowBirths = 0;
		this.rowDeaths = 0;
		this.rowMinX = this.engine.width;
		this.rowMaxX = 0;
		this.rowMinY = this.engine.height;
		this.rowMaxY = 0;
		this.rowMinX1 = this.engine.width;
		this.rowMaxX1 = 0;
		this.rowMinY1 = this.engine.height;
		this.rowMaxY1 = 0;
	};

	// update the life grid region using computed counts for deterministic rules
	HROT.prototype.updateGridFromCountsHROTNormal = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {boolean} */ useAlternate) {
		var	/** @type {number} */ y = 0,
			/** @type {BoundingBox} */ zoomBox = this.engine.zoomBox,
			/** @type {BoundingBox} */ HROTBox = this.engine.HROTBox,
			/** @const {number} */ from = leftX - this.xrange,
			/** @const {number} */ to = rightX + this.xrange,
			/** @type {Uint8Array} */ comboList = useAlternate ? this.altComboList : this.comboList,
			/** @type {Array<Int32Array>} */ counts = this.counts,

			// maximum generations state
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,

			// maximum dead state number
			/** @const {number} */ deadState = this.engine.historyStates,

			// minimum dead state number
			/** @const {number} */ minDeadState = (this.engine.historyStates > 0 ? 1 : 0);

		// compute next generation
		this.resetRowStats();
		if (this.scount === 2) {
			// 2 state version
			for (y = bottomY - this.yrange; y <= topY + this.yrange; y += 1) {
				this.updateRow2(y, counts[y], 0, from, to, comboList);
			}
		} else {
			// >2 state version
			this.createRowLookups(maxGenState, deadState, minDeadState);
			for (y = bottomY - this.yrange; y <= topY + this.yrange; y += 1) {
				this.updateRowN(y, counts[y], 0, from, to, comboList, deadState, minDeadState);
			}
		}

		// save population and bounding box
		this.engine.population = this.rowPopulation;
		this.engine.births = this.rowBirths;
		this.engine.deaths = this.rowDeaths;

		// don't update bounding box if zero population
		if (this.rowPopulation > 0) {
			zoomBox.leftX = this.rowMinX;
			zoomBox.rightX = this.rowMaxX;
			zoomBox.bottomY = this.rowMinY;
			zoomBox.topY = this.rowMaxY;
			HROTBox.leftX = this.rowMinX1;
			HROTBox.rightX = this.rowMaxX1;
			HROTBox.bottomY = this.rowMinY1;
			HROTBox.topY = this.rowMaxY1;
		}
	};

	// update the life grid region using computed counts
	HROT.prototype.updateGridFromCountsHROT = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {boolean} */ useAlternate) {
		var	/** @type {number} */ timing = performance.now(),
			/** @type {number} */ maxGeneration = this.scount - 1,
			/** @type {BoundingBox} */ zoomBox = this.engine.zoomBox,
			/** @type {BoundingBox} */ HROTBox = this.engine.HROTBox;

		if (this.useRandom) {
			this.updateGridFromCountsHROTRandom(leftX, bottomY, rightX, topY, useAlternate);
		} else {
			if (Controller.useWASM && Controller.wasmEnableUpdateGridFromCounts && this.engine.view.wasmEnabled) {
				if (maxGeneration === 1) {
					WASM.updateGridFromCounts2(
						this.engine.colourGrid.whole.byteOffset | 0,
						this.engine.colourGrid[0].length | 0,
						this.engine.colourTileHistoryGrid.whole.byteOffset | 0,
						this.engine.colourTileHistoryGrid[0].length | 0,
						this.counts.whole.byteOffset | 0,
						this.counts[0].length | 0,
						useAlternate ? (this.altComboList.byteOffset | 0) : (this.comboList.byteOffset | 0),
						bottomY | 0, leftX | 0, topY | 0, rightX | 0,
						this.xrange | 0, this.yrange | 0,
						LifeConstants.aliveStart | 0, this.engine.agePenMax() | 0, this.engine.historyPenStart() | 0, LifeConstants.deadMin | 0, this.engine.historyPenSnap() | 0,
						this.sharedBuffer.byteOffset | 0,
						this.engine.width | 0, this.engine.height | 0
					);
				} else {
					WASM.updateGridFromCountsN(
						this.engine.colourGrid.whole.byteOffset | 0,
						this.engine.colourGrid[0].length | 0,
						this.engine.colourTileHistoryGrid.whole.byteOffset | 0,
						this.engine.colourTileHistoryGrid[0].length | 0,
						this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
						useAlternate ? (this.altComboList.byteOffset | 0) : (this.comboList.byteOffset | 0),
						bottomY | 0, leftX | 0, topY | 0, rightX | 0,
						this.xrange | 0, this.yrange | 0,
						this.engine.historyStates | 0, (this.engine.multiNumStates + this.engine.historyStates - 1) | 0, (this.engine.historyStates > 0 ? 1 : 0) | 0,
						this.sharedBuffer.byteOffset | 0,
						this.engine.width | 0, this.engine.height | 0
					);
				}

				// save population and bounding box
				this.engine.population = this.sharedBuffer[8];
				this.engine.births = this.sharedBuffer[9];
				this.engine.deaths = this.sharedBuffer[10];

				// don't update bounding box if zero population
				if (this.engine.population > 0) {
					zoomBox.leftX = this.sharedBuffer[0];
					zoomBox.rightX = this.sharedBuffer[1];
					zoomBox.bottomY = this.sharedBuffer[2];
					zoomBox.topY = this.sharedBuffer[3];
					HROTBox.leftX = this.sharedBuffer[4];
					HROTBox.rightX = this.sharedBuffer[5];
					HROTBox.bottomY = this.sharedBuffer[6];
					HROTBox.topY = this.sharedBuffer[7];
				}
			} else {
				this.updateGridFromCountsHROTNormal(leftX, bottomY, rightX, topY, useAlternate);
			}
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("gridFromCounts", timing, Controller.useWASM && Controller.wasmEnableUpdateGridFromCounts && this.engine.view.wasmEnabled);
		}
	};

	// weighted generations neighbourhood optimized range 1 version
	HROT.prototype.nextGenerationWeightedGenerations = function(/** @type {number} */ bottomY, /** @type {number} */ topY, /** @type {number} */ leftX, /** @type {number} */ rightX, /** @type {number} */ range) {
		var	/** @type {number} */ y,
			/** @type {number} */ x,
			/** @type {number} */ xm1,
			/** @type {number} */ xp1,
			/** @type {number} */ count,
			/** @type {Int8Array} */ weightedNeighbourhood = this.weightedNeighbourhood,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ stateWeights = this.createStateWeights(this.engine.multiNumStates + this.engine.historyStates - 1),
			/** @const {number} */ w0 = weightedNeighbourhood[0],
			/** @const {number} */ w1 = weightedNeighbourhood[1],
			/** @const {number} */ w2 = weightedNeighbourhood[2],
			/** @const {number} */ w3 = weightedNeighbourhood[3],
			/** @const {number} */ w4 = weightedNeighbourhood[4],
			/** @const {number} */ w5 = weightedNeighbourhood[5],
			/** @const {number} */ w6 = weightedNeighbourhood[6],
			/** @const {number} */ w7 = weightedNeighbourhood[7],
			/** @const {number} */ w8 = weightedNeighbourhood[8];

		for (y = bottomY - range; y <= topY + range; y += 1) {
			countRow = counts[y];
			x = leftX - range;
			xm1 = x - 1;
			xp1 = x + 1;
			while (x <= rightX + range) {
				count = 0;
				colourRow = colourGrid[y - 1];
				count += w0 * stateWeights[colourRow[xm1]];
				count += w1 * stateWeights[colourRow[x]];
				count += w2 * stateWeights[colourRow[xp1]];
				colourRow = colourGrid[y];
				count += w3 * stateWeights[colourRow[xm1]];
				count += w4 * stateWeights[colourRow[x]];
				count += w5 * stateWeights[colourRow[xp1]];
				colourRow = colourGrid[y + 1];
				count += w6 * stateWeights[colourRow[xm1]];
				count += w7 * stateWeights[colourRow[x]];
				count += w8 * stateWeights[colourRow[xp1]];
				countRow[x] = count;
				x += 1;
				xm1 += 1;
				xp1 += 1;
			}
		}
	};

	// weighted neighbourhood optimized range 1 version
	HROT.prototype.nextGenerationWeighted2R1 = function(/** @type {number} */ bottomY, /** @type {number} */ topY, /** @type {number} */ leftX, /** @type {number} */ rightX, /** @type {number} */ range) {
		var	/** @type {number} */ y = 0,
			/** @type {number} */ x = 0,
			/** @type {number} */ i = 0,
			/** @type {number} */ j = 0,
			/** @type {number} */ cells = 0,
			/** @type {Int8Array} */ weightedNeighbourhood = this.weightedNeighbourhood,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid,
			/** @type {Uint8Array} */ colourRow0 = null,
			/** @type {Uint8Array} */ colourRow1 = null,
			/** @type {Uint8Array} */ colourRow2 = null,
			/** @type {Int32Array} */ countRow = null,
			/** @const {number} */ to = rightX + range,

			// total weight for each combination of alive cells
			/** @type {Int32Array} */ weights = new Int32Array(512);

		for (i = 0; i < 512; i += 1) {
			for (j = 0; j < 9; j += 1) {
				if ((i & (256 >> j)) !== 0) {
					weights[i] += weightedNeighbourhood[j];
				}
			}
		}

		for (y = bottomY - range; y <= topY + range; y += 1) {
			countRow = this.counts[y];
			colourRow0 = colourGrid[y - 1];
			colourRow1 = colourGrid[y];
			colourRow2 = colourGrid[y + 1];

			// get the first two columns of cells (alive cells have bit 6 set)
			x = leftX - range;
			cells = (colourRow0[x - 1] & 64) << 1 | (colourRow1[x - 1] & 64) >> 2 | (colourRow2[x - 1] & 64) >> 5 |
				(colourRow0[x] & 64) | (colourRow1[x] & 64) >> 3 | (colourRow2[x] & 64) >> 6;
			while (x <= to) {
				// move the cells left and add the next column
				cells = ((cells << 1) & 0x1b6) | (colourRow0[x + 1] & 64) | (colourRow1[x + 1] & 64) >> 3 | (colourRow2[x + 1] & 64) >> 6;
				countRow[x] = weights[cells];
				x += 1;
			}
		}
	};

	// get the cells in each row of a neighbourhood (as offsets from the middle)
	/** @returns {Array<Array<number>>} */
	HROT.prototype.getNeighbourhoodRows = function(/** @type {number} */ type, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Array<number>>} */ rows = [],
			/** @type {Array<number>} */ row = null,
			/** @type {number} */ i = 0,
			/** @type {number} */ j = 0,
			/** @type {number} */ k = 0,
			/** @type {number} */ start = 0,
			/** @type {number} */ from = 0,
			/** @type {number} */ to = 0,
			/** @type {Int16Array} */ list = this.neighbourList;

		for (j = -yrange; j <= yrange; j += 1) {
			row = [];

			// range of cells to add
			from = 1;
			to = 0;

			switch (type) {
				case this.manager.hexHROT:
					from = (j < 0 ? -xrange : -xrange + j);
					to = (j < 0 ? xrange + j : xrange);
					break;

				case this.manager.vonNeumannHROT:
					to = yrange - Math.abs(j);
					from = -to;
					break;

				case this.manager.saltireHROT:
					row = (j === 0 ? [0] : [-j, j]);
					break;

				case this.manager.starHROT:
					if (j === 0) {
						from = -xrange;
						to = xrange;
					} else {
						row = [-j, 0, j];
					}
					break;

				case this.manager.weightedHROT:
					from = -xrange;
					to = xrange;
					break;

				case this.manager.crossHROT:
					if (j === 0) {
						from = -xrange;
						to = xrange;
					} else {
						row = [0];
					}
					break;

				case this.manager.hashHROT:
					if (j === 1 || j === -1) {
						from = -xrange;
						to = xrange;
					} else {
						row = (j === 0 ? [-1, 0, 1] : [-1, 1]);
					}
					break;

				case this.manager.asteriskHROT:
					if (j === 0) {
						from = -xrange;
						to = xrange;
					} else {
						row = [0, j];
					}
					break;

				case this.manager.tripodHROT:
					if (j === 0) {
						from = -xrange;
						to = 0;
					} else {
						row = [j < 0 ? 0 : j];
					}
					break;

				case this.manager.checkerHROT:
				case this.manager.alignedCheckerHROT:
					// (the middle cell is always included)
					start = (type === this.manager.checkerHROT ? 1 : 0);
					if (((j + yrange) & 1) !== 0) {
						start = 1 - start;
					}
					for (i = -xrange + start; i <= xrange - start; i += 2) {
						row[row.length] = i;
					}
					if (j === 0 && type === this.manager.checkerHROT) {
						row[row.length] = 0;
					}
					break;

				case this.manager.customHROT:
					i = 0;
					while (i < list.length) {
						k = list[i + 1];
						if (list[i] === j) {
							for (start = i + 2; start < i + 2 + k; start += 1) {
								row[row.length] = list[start];
							}
						}
						i += k + 2;
					}
					break;

				default:
					// L2 or circular
					to = this.widths[j + yrange];
					from = -to;
					break;
			}

			for (i = from; i <= to; i += 1) {
				row[row.length] = i;
			}
			rows[rows.length] = row;
		}

		return rows;
	};

	// create the plan for counting a neighbourhood 4 cells at a time
	// (each different row of cells is created from another one if that needs fewer additions)
	HROT.prototype.createCountPlan = function(/** @type {number} */ type, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Array<number>>} */ rows = this.getNeighbourhoodRows(type, xrange, yrange),
			/** @const {number} */ middle = xrange,
			/** @const {number} */ width = xrange + xrange + 1,
			/** @type {Array<string>} */ keys = [],
			/** @type {Array<Array<number>>} */ windows = [],
			/** @type {Array<number>} */ row = null,
			/** @type {Array<number>} */ weights = null,
			/** @type {Array<number>} */ changes = null,
			/** @type {Array<number>} */ best = null,
			/** @type {number} */ bestCount = 0,
			/** @type {number} */ count = 0,
			/** @type {number} */ total = 0,
			/** @type {number} */ negative = 0,
			/** @type {number} */ base = 0,
			/** @type {number} */ i = 0,
			/** @type {number} */ j = 0,
			/** @type {number} */ k = 0,
			/** @type {string} */ key = "";

		this.countPlanRows = [];
		this.countPlanBase = [];
		this.countPlanCells = [];
		this.countPlanWeights = [];

		for (j = 0; j < rows.length; j += 1) {
			// get the weight of each cell in the row
			row = rows[j];
			weights = new Array(width).fill(0);
			for (i = 0; i < row.length; i += 1) {
				k = (type === this.manager.weightedHROT ? this.weightedNeighbourhood[j * width + i] : 1);
				weights[row[i] + middle] += k;
				total += Math.abs(k);
				if (k < 0) {
					negative -= k;
				}
			}
			key = weights.join();
			best = weights;
			bestCount = weights.filter(x => x !== 0).length;
			if (bestCount === 0) {
				this.countPlanRows[j] = -1;
			} else {
				i = keys.indexOf(key);
				if (i === -1) {
					// find whether to start from another row
					base = -1;
					for (i = 0; i < windows.length; i += 1) {
						changes = weights.slice();
						count = 0;
						for (k = 0; k < width; k += 1) {
							changes[k] -= windows[i][k];
							if (changes[k] !== 0) {
								count += 1;
							}
						}
						if (count < bestCount) {
							base = i;
							best = changes;
							bestCount = count;
						}
					}
					i = keys.length;
					keys[i] = key;
					windows[i] = weights;
					this.countPlanBase[i] = base;
					this.countPlanCells[i] = [];
					this.countPlanWeights[i] = [];
					for (k = 0; k < width; k += 1) {
						if (best[k] !== 0) {
							this.countPlanCells[i].push(k - middle);
							this.countPlanWeights[i].push(best[k]);
						}
					}
				}
				this.countPlanRows[j] = i;
			}
		}

		// each count must fit in 8 bits after adding enough to make it positive
		this.countPlanBias = negative;
		this.countPlanValid = (total <= 255);
	};

	// add (or subtract) cells a number of columns away to a row multiplied by a weight, 4 cells at a time
	HROT.prototype.addCells4 = function(/** @type {Uint32Array} */ target, /** @type {Uint32Array} */ cells, /** @type {number} */ offset, /** @type {number} */ first, /** @type {number} */ last, /** @type {number} */ weight) {
		var	/** @const {number} */ group = this.countPad + (offset >> 2),
			/** @const {number} */ right = (offset & 3) << 3,
			/** @const {number} */ left = 31 - right,
			/** @type {number} */ i = 0;

		if (weight === -1) {
			for (i = first; i <= last; i += 1) {
				target[i] = target[i] - ((cells[i + group] >>> right) | ((cells[i + group + 1] << 1) << left)) | 0;
			}
		} else if (weight === 1) {
			for (i = first; i <= last; i += 1) {
				target[i] = target[i] + ((cells[i + group] >>> right) | ((cells[i + group + 1] << 1) << left)) | 0;
			}
		} else {
			for (i = first; i <= last; i += 1) {
				target[i] = target[i] + Math.imul((cells[i + group] >>> right) | ((cells[i + group + 1] << 1) << left), weight) | 0;
			}
		}
	};

	// create the counts for each different row of the neighbourhood from one row of the grid
	HROT.prototype.createCountRows = function(/** @type {number} */ y, /** @type {number} */ slot, /** @type {number} */ slots, /** @type {number} */ first, /** @type {number} */ last, /** @type {number} */ maxGenState) {
		var	/** @type {Uint32Array} */ colourRow = this.engine.colourGrid32[y],
			/** @type {Uint32Array} */ cells = this.countCells,
			/** @type {Uint32Array} */ target = null,
			/** @type {Array<number>} */ list = null,
			/** @const {number} */ pad = this.countPad,
			/** @const {number} */ groups = this.engine.width >> 2,
			/** @const {number} */ state = (maxGenState * 0x01010101) | 0,
			/** @type {number} */ i = 0,
			/** @type {number} */ j = 0,
			/** @type {number} */ value = 0,
			/** @type {number} */ used = 0,
			/** @const {number} */ from = Math.max(0, first - pad),
			/** @const {number} */ to = Math.min(groups - 1, last + pad);

		// cells outside the grid are empty
		cells.fill(0, first, from + pad);
		cells.fill(0, to + pad + 1, last + pad + pad + 1);

		// get 1 for each alive cell
		if (maxGenState === 0) {
			for (i = from; i <= to; i += 1) {
				value = colourRow[i];
				value = ((value >>> 6) | (value >>> 7)) & 0x01010101;
				cells[i + pad] = value;
				used |= value;
			}
		} else {
			for (i = from; i <= to; i += 1) {
				// find the bytes equal to the state
				value = colourRow[i] ^ state;
				value = (~(((value & 0x7f7f7f7f) + 0x7f7f7f7f) | value) >>> 7) & 0x01010101;
				cells[i + pad] = value;
				used |= value;
			}
		}

		this.countSlotUsed[slot] = (used !== 0 ? 1 : 0);
		if (used !== 0) {
			for (j = 0; j < this.countPlanBase.length; j += 1) {
				target = this.countWindows[j * slots + slot];
				if (this.countPlanBase[j] === -1) {
					target.fill(0, first, last + 1);
				} else {
					target.set(this.countWindows[this.countPlanBase[j] * slots + slot].subarray(first, last + 1), first);
				}
				list = this.countPlanCells[j];
				for (i = 0; i < list.length; i += 1) {
					this.addCells4(target, cells, list[i], first, last, this.countPlanWeights[j][i]);
				}
			}
		}
	};

	// count neighbours 4 cells at a time for neighbourhoods with a total weight of up to 255
	// (maxGenState is the colour of alive cells or 0 for 2-state patterns)
	// returns false if the neighbourhood isn't supported
	/** @returns {boolean} */
	HROT.prototype.countNeighbours4 = function(/** @type {number} */ type, /** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange, /** @type {number} */ maxGenState) {
		var	/** @type {string} */ key = type + "," + xrange + "," + yrange,
			/** @const {number} */ x1 = leftX - xrange,
			/** @const {number} */ x2 = rightX + xrange,
			/** @const {number} */ first = x1 >> 2,
			/** @const {number} */ last = x2 >> 2,
			/** @const {number} */ slots = yrange + yrange + 1,
			/** @const {number} */ size = (this.engine.width >> 2) + 1,
			/** @type {Uint32Array} */ sums = null,
			/** @type {Uint32Array} */ row1 = null,
			/** @type {Uint32Array} */ row2 = null,
			/** @type {Int32Array} */ countRow = null,
			/** @type {number} */ x = 0,
			/** @type {number} */ y = 0,
			/** @type {number} */ i = 0,
			/** @type {number} */ j = 0,
			/** @type {number} */ slot = 0,
			/** @type {number} */ bias = 0,
			/** @type {number} */ value = 0;

		// create the plan if the neighbourhood changed
		if (type === this.manager.customHROT) {
			key += "," + this.neighbourList.join();
		} else if (type === this.manager.weightedHROT) {
			key += "," + this.weightedNeighbourhood.join();
		} else {
			if (type === this.manager.l2HROT || type === this.manager.circularHROT) {
				key += "," + this.widths.join();
			}
		}
		if (key !== this.countPlanKey) {
			this.countPlanKey = key;
			this.createCountPlan(type, xrange, yrange);
		}
		if (!this.countPlanValid || this.isTriangular || x1 < 0 || x2 >= this.engine.width) {
			return false;
		}

		bias = this.countPlanBias;

		// allocate the rows if needed
		this.countPad = (xrange >> 2) + 2;
		if (this.countCells === null || this.countCells.length < size + 2 * this.countPad + 2) {
			this.countCells = new Uint32Array(size + 2 * this.countPad + 2);
		}
		if (this.countSums === null || this.countSums.length < size) {
			this.countSums = new Uint32Array(size);
			this.countWindows = [];
		}
		if (this.countSlotUsed.length < slots) {
			this.countSlotUsed = new Uint8Array(slots);
		}
		while (this.countWindows.length < slots * this.countPlanBase.length) {
			this.countWindows[this.countWindows.length] = new Uint32Array(this.countSums.length);
		}
		sums = this.countSums;

		// get the rows below the first
		for (y = bottomY - yrange - yrange; y < bottomY; y += 1) {
			this.createCountRows(y, y % slots, slots, first, last, maxGenState);
		}

		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			// get the next row
			this.createCountRows(y + yrange, (y + yrange) % slots, slots, first, last, maxGenState);

			// add the rows (two at a time)
			row1 = null;
			value = 0;
			for (j = 0; j < slots; j += 1) {
				slot = (y - yrange + j) % slots;
				if (this.countSlotUsed[slot] !== 0 && this.countPlanRows[j] !== -1) {
					if (row1 === null) {
						row1 = this.countWindows[this.countPlanRows[j] * slots + slot];
					} else {
						row2 = this.countWindows[this.countPlanRows[j] * slots + slot];
						if (value === 0) {
							for (i = first; i <= last; i += 1) {
								sums[i] = row1[i] + row2[i] | 0;
							}
						} else {
							for (i = first; i <= last; i += 1) {
								sums[i] = sums[i] + row1[i] + row2[i] | 0;
							}
						}
						value = 1;
						row1 = null;
					}
				}
			}
			if (row1 !== null) {
				if (value === 0) {
					sums.set(row1.subarray(first, last + 1), first);
				} else {
					for (i = first; i <= last; i += 1) {
						sums[i] = sums[i] + row1[i] | 0;
					}
				}
				value = 1;
			}

			// save the counts
			countRow = this.counts[y];
			if (value === 0) {
				countRow.fill(0, x1, x2 + 1);
			} else {
				if (bias !== 0) {
					// make every count positive
					value = Math.imul(bias, 0x01010101);
					for (i = first; i <= last; i += 1) {
						sums[i] = sums[i] + value | 0;
					}
				}
				x = x1;
				while (x <= x2 && (x & 3) !== 0) {
					countRow[x] = (sums[x >> 2] >>> ((x & 3) << 3)) & 255;
					x += 1;
				}
				while (x + 3 <= x2) {
					value = sums[x >> 2] | 0;
					countRow[x] = value & 255;
					countRow[x + 1] = (value >> 8) & 255;
					countRow[x + 2] = (value >> 16) & 255;
					countRow[x + 3] = value >>> 24;
					x += 4;
				}
				while (x <= x2) {
					countRow[x] = (sums[x >> 2] >>> ((x & 3) << 3)) & 255;
					x += 1;
				}
				if (bias !== 0) {
					for (x = x1; x <= x2; x += 1) {
						countRow[x] -= bias;
					}
				}
			}
		}

		return true;
	};

	// 2-state corner/edge
	HROT.prototype.nextGenerationCornerEdge2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationCornerEdge && this.engine.view.wasmEnabled) {
			WASM.nextGenerationCornerEdge2(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				LifeConstants.aliveStart | 0,
				this.cornerRange | 0,
				this.edgeRange | 0
			);
		} else {
			this.nextGenerationCornerEdge2JS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTCorner", timing, Controller.useWASM && Controller.wasmEnableNextGenerationCornerEdge && this.engine.view.wasmEnabled);
		}
	}

	// 2-state corner/edge Javascript version
	HROT.prototype.nextGenerationCornerEdge2JS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ count,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @const {number} */ cornerRange = this.cornerRange,
			/** @const {number} */ edgeRange = this.edgeRange,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// corner/edge
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;

				// corners
				colourRow = colourGrid[y - cornerRange];
				if (colourRow[x - cornerRange] >= aliveStart) {
					count += 1;
				}
				if (colourRow[x + cornerRange] >= aliveStart) {
					count += 1;
				}
				colourRow = colourGrid[y + cornerRange];
				if (colourRow[x - cornerRange] >= aliveStart) {
					count += 1;
				}
				if (colourRow[x + cornerRange] >= aliveStart) {
					count += 1;
				}

				// edges
				if (colourGrid[y - edgeRange][x] >= aliveStart) {
					count += 1;
				}
				if (colourGrid[y + edgeRange][x] >= aliveStart) {
					count += 1;
				}
				colourRow = colourGrid[y];
				if (colourRow[x - edgeRange] >= aliveStart) {
					count += 1;
				}
				if (colourRow[x + edgeRange] >= aliveStart) {
					count += 1;
				}

				// survival
				if (colourRow[x] >= aliveStart) {
					count += 1;
				}

				// save count
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// 2-state asterisk
	HROT.prototype.nextGenerationAsterisk2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationAsterisk && this.engine.view.wasmEnabled) {
			WASM.nextGenerationAsterisk2(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				LifeConstants.aliveStart | 0
			);
		} else {
			this.nextGenerationAsterisk2JS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTAsterisk", timing, Controller.useWASM && Controller.wasmEnableNextGenerationAsterisk && this.engine.view.wasmEnabled);
		}
	}

	// 2-state asterisk Javascript version
	HROT.prototype.nextGenerationAsterisk2JS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.asteriskHROT, leftX, bottomY, rightX, topY, xrange, yrange, 0)) {
			return;
		}

		// asterisk
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;
				for (j = -yrange; j < 0; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x] >= aliveStart) {
						count += 1;
					}
					if (colourRow[x + j] >= aliveStart) {
						count += 1;
					}
				}
				colourRow = colourGrid[y];
				for (i = -xrange; i <= xrange; i += 1) {
					if (colourRow[x + i] >= aliveStart) {
						count += 1;
					}
				}
				for (j = 1; j <= xrange; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x] >= aliveStart) {
						count += 1;
					}
					if (colourRow[x + j] >= aliveStart) {
						count += 1;
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// 2-state tripod
	HROT.prototype.nextGenerationTripod2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationTripod && this.engine.view.wasmEnabled) {
			WASM.nextGenerationTripod2(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				LifeConstants.aliveStart | 0
			);
		} else {
			this.nextGenerationTripod2JS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTTripod", timing, Controller.useWASM && Controller.wasmEnableNextGenerationTripod && this.engine.view.wasmEnabled);
		}
	}

	// 2-state tripod
	HROT.prototype.nextGenerationTripod2JS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.tripodHROT, leftX, bottomY, rightX, topY, xrange, yrange, 0)) {
			return;
		}

		// tripod
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;
				for (j = -yrange; j < 0; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x] >= aliveStart) {
						count += 1;
					}
				}
				colourRow = colourGrid[y];
				for (i = -xrange; i <= 0; i += 1) {
					if (colourRow[x + i] >= aliveStart) {
						count += 1;
					}
				}
				for (j = 1; j <= xrange; j += 1) {
					if (colourGrid[y + j][x + j] >= aliveStart) {
						count += 1;
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// 2-state weighted
	HROT.prototype.nextGenerationWeighted2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationWeighted && this.engine.view.wasmEnabled) {
			if (this.weightedStates === null) {
				// no weighted states
				WASM.nextGenerationWeighted2(
					this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
					this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
					this.weightedNeighbourhood.byteOffset | 0, this.weightedNeighbourhood.length | 0,
					leftX | 0, bottomY | 0,
					rightX | 0, topY | 0,
					xrange | 0, yrange | 0,
					LifeConstants.aliveStart | 0,
					this.isTriangular
				);
			} else {
				// weighted states
				WASM.nextGenerationWeightedStates2(
					this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
					this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
					this.weightedNeighbourhood.byteOffset | 0, this.weightedNeighbourhood.length | 0,
					this.weightedStates.byteOffset | 0,
					leftX | 0, bottomY | 0,
					rightX | 0, topY | 0,
					xrange | 0, yrange | 0,
					LifeConstants.aliveStart | 0,
					this.isTriangular
				);
			}
		} else {
			this.nextGenerationWeighted2JS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTWeighted", timing, Controller.useWASM && Controller.wasmEnableNextGenerationWeighted && this.engine.view.wasmEnabled);
		}
	}

	// 2-state weighted Javascript version
	HROT.prototype.nextGenerationWeighted2JS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ k,
			/** @type {number} */ l,
			/** @type {number} */ deadWeight,
			/** @type {number} */ aliveWeight,
			/** @type {number} */ count,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// weighted
		if (this.weightedStates === null) {
			// no weighted states
			if (xrange === 1 && yrange === 1 && !this.isTriangular) {
				this.nextGenerationWeighted2R1(bottomY, topY, leftX, rightX, xrange);
			} else if (!this.countNeighbours4(this.manager.weightedHROT, leftX, bottomY, rightX, topY, xrange, yrange, 0)) {
				for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
					countRow = counts[y];
					x = leftX - xrange;
					while (x <= rightX + xrange) {
						if (this.isTriangular && (((x + y) & 1) !== 0)) {
							l = -(xrange + xrange + 1);
							k = this.weightedNeighbourhood.length + l;
							l += l;
						} else {
							k = 0;
							l = 0;
						}
						count = 0;
						for (j = -yrange; j <= yrange; j += 1) {
							colourRow = colourGrid[y + j];
							for (i = -xrange; i <= xrange; i += 1) {
								if (colourRow[x + i] >= aliveStart) {
									count += this.weightedNeighbourhood[k];
								}
								k += 1;
							}
							k += l;
						}
						countRow[x] = count;
						x += 1;
					}
				}
			}
		} else {
			// weighted states
			deadWeight = this.weightedStates[0];
			aliveWeight = this.weightedStates[1];
			for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
				countRow = counts[y];
				x = leftX - xrange;
				while (x <= rightX + xrange) {
					if (this.isTriangular && (((x + y) & 1) !== 0)) {
						l = -(xrange + xrange + 1);
						k = this.weightedNeighbourhood.length + l;
						l += l;
					} else {
						k = 0;
						l = 0;
					}
					count = 0;
					for (j = -yrange; j <= yrange; j += 1) {
						colourRow = colourGrid[y + j];
						for (i = -xrange; i <= xrange; i += 1) {
							if (colourRow[x + i] >= aliveStart) {
								count += this.weightedNeighbourhood[k] * aliveWeight;
							} else {
								count += this.weightedNeighbourhood[k] * deadWeight;
							}
							k += 1;
						}
						k += l;
					}
					countRow[x] = count;
					x += 1;
				}
			}
		}
	};

	// 2-state custom
	HROT.prototype.nextGenerationCustom2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationCustom && this.engine.view.wasmEnabled) {
			WASM.nextGenerationCustom2(
				this.counts.whole.byteOffset | 0,
				this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				this.neighbourList.byteOffset | 0, this.neighbourList.length | 0,
				leftX | 0, bottomY | 0,
				rightX | 0, topY | 0,
				xrange | 0, yrange | 0,
				LifeConstants.aliveStart | 0,
				this.isTriangular
			);
		} else {
			this.nextGenerationCustom2JS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTCustom", timing, Controller.useWASM && Controller.wasmEnableNextGenerationCustom && this.engine.view.wasmEnabled);
		}
	}

	// 2-state custom Javascript version
	HROT.prototype.nextGenerationCustom2JS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ k,
			/** @type {number} */ l,
			/** @type {number} */ count,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Int16Array} */ neighbourList = this.neighbourList,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.customHROT, leftX, bottomY, rightX, topY, xrange, yrange, 0)) {
			return;
		}

		// custom
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;
				j = 0;
				while (j < neighbourList.length) {
					// get the row number
					i = neighbourList[j];
					if (this.isTriangular && (((x + y) & 1) === 0)) {
						i = -i;
					}
					j += 1;
					colourRow = colourGrid[y + i];

					// get the count of items in the row
					k = neighbourList[j];
					j += 1;
					for (l = j; l < j + k; l += 1) {
						if (colourRow[x + neighbourList[l]] >= aliveStart) {
							count += 1;
						}
					}
					j += k;
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// 2-state hash
	HROT.prototype.nextGenerationHash2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationHash && this.engine.view.wasmEnabled) {
			WASM.nextGenerationHash2(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				LifeConstants.aliveStart | 0
			);
		} else {
			this.nextGenerationHash2JS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTHash", timing, Controller.useWASM && Controller.wasmEnableNextGenerationHash && this.engine.view.wasmEnabled);
		}
	}

	// 2-state hash Javascript
	HROT.prototype.nextGenerationHash2JS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @type {number} */ rowCount,
			/** @type {number} */ rowCount2,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.hashHROT, leftX, bottomY, rightX, topY, xrange, yrange, 0)) {
			return;
		}

		// hash
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			// for the first cell count the entire neighbourhood
			count = 0;
			rowCount = 0;
			rowCount2 = 0;
			for (j = -yrange; j <= yrange; j += 1) {
				colourRow = colourGrid[y + j];
				if (j === 1) {
					for (i = -xrange; i <= xrange; i += 1) {
						if (colourRow[x + i] >= aliveStart) {
							rowCount += 1;
						}
					}
				} else {
					if (j === -1) {
						for (i = -xrange; i <= xrange; i += 1) {
							if (colourRow[x + i] >= aliveStart) {
								rowCount2 += 1;
							}
						}
					} else {
						if (colourRow[x - 1] >= aliveStart) {
							count += 1;
						}
						if (colourRow[x + 1] >= aliveStart) {
							count += 1;
						}
					}
				}
			}
			if (colourGrid[y][x] >= aliveStart) {
				count += 1;
			}
			countRow[x] = count + rowCount + rowCount2;
			x += 1;

			// handle remaining rows
			while (x <= rightX + xrange) {
				count = 0;
				for (j = -yrange; j <= yrange; j += 1) {
					colourRow = colourGrid[y + j];
					if (j === 1) {
						if (colourRow[x - xrange - 1] >= aliveStart) {
							rowCount -= 1;
						}
						if (colourRow[x + xrange] >= aliveStart) {
							rowCount += 1;
						}
					} else {
						if (j === -1) {
							if (colourRow[x - xrange - 1] >= aliveStart) {
								rowCount2 -= 1;
							}
							if (colourRow[x + xrange] >= aliveStart) {
								rowCount2 += 1;
							}
						} else {
							if (colourRow[x - 1] >= aliveStart) {
								count += 1;
							}
							if (colourRow[x + 1] >= aliveStart) {
								count += 1;
							}
						}
					}
				}
				// check for survival
				if (colourGrid[y][x] >= aliveStart) {
					count += 1;
				}
				countRow[x] = count + rowCount + rowCount2;
				x += 1;
			}
		}
	};

	// 2-state checkerboard or aligned checkerboard
	HROT.prototype.nextGenerationCheckerBoth2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange, /** @type {number} */ start) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @type {number} */ count2,
			/** @type {number} */ offset,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4((start === 1 ? this.manager.checkerHROT : this.manager.alignedCheckerHROT), leftX, bottomY, rightX, topY, xrange, yrange, 0)) {
			return;
		}

		// checkerboard
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;

			// for the first two cells in a row count the entire neighbourhood
			count = 0;
			offset = start;
			for (j = -yrange; j <= yrange; j += 1) {
				colourRow = colourGrid[y + j];
				for (i = -xrange + offset; i <= xrange - offset; i += 2) {
					if (colourRow[x + i] >= aliveStart) {
						count += 1;
					}
				}
				offset = 1 - offset;
			}

			// check for survival
			if (start === 1) {
				if (colourGrid[y][x] >= aliveStart) {
					count += 1;
				}
			}
			countRow[x] = count;
			x += 1;

			// check if there are two cells in the row
			if (x <= rightX + xrange) {
				count2 = 0;
				offset = start;
				for (j = -yrange; j <= yrange; j += 1) {
					colourRow = colourGrid[y + j];
					for (i = -xrange + offset; i <= xrange - offset; i += 2) {
						if (colourRow[x + i] >= aliveStart) {
							count2 += 1;
						}
					}
					offset = 1 - offset;
				}

				// check for survival
				if (start === 1) {
					if (colourGrid[y][x] >= aliveStart) {
						count2 += 1;
					}
				}
				countRow[x] = count2;
				x += 1;

				// for the remaining cell pairs on the row subtract the left and add the right cells
				while (x <= rightX + xrange) {
					offset = start;
					for (j = -yrange; j <= yrange; j += 1) {
						colourRow = colourGrid[y + j];
						if (colourRow[x - xrange + offset - 2] >= aliveStart) {
							count -= 1;
						}
						if (colourRow[x + xrange - offset] >= aliveStart) {
							count += 1;
						}
						offset = 1 - offset;
					}

					// check for survival
					if (start === 1) {
						if (colourGrid[y][x - 2] >= aliveStart) {
							count -= 1;
						}
						if (colourGrid[y][x] >= aliveStart) {
							count += 1;
						}
					}
					countRow[x] = count;
					x += 1;

					if (x <= rightX + xrange) {
						offset = start;
						for (j = -yrange; j <= yrange; j += 1) {
							colourRow = colourGrid[y + j];
							if (colourRow[x - xrange + offset - 2] >= aliveStart) {
								count2 -= 1;
							}
							if (colourRow[x + xrange - offset] >= aliveStart) {
								count2 += 1;
							}
							offset = 1 - offset;
						}

						// check for survival
						if (start === 1) {
							if (colourGrid[y][x - 2] >= aliveStart) {
								count2 -= 1;
							}
							if (colourGrid[y][x] >= aliveStart) {
								count2 += 1;
							}
						}
						countRow[x] = count2;
						x += 1;
					}
				}
			}
		}
	};

	// 2-state checkerboard
	HROT.prototype.nextGenerationCheckerboard2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationCheckerboard && this.engine.view.wasmEnabled) {
			WASM.nextGenerationCheckerboard2(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				leftX | 0,
				bottomY | 0,
				rightX | 0,
				topY | 0,
				xrange | 0,
				yrange | 0,
				LifeConstants.aliveStart
			);
		} else {
			this.nextGenerationCheckerBoth2(leftX, bottomY, rightX, topY, xrange, yrange, 1);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTChecker", timing, Controller.useWASM && Controller.wasmEnableNextGenerationCheckerboard && this.engine.view.wasmEnabled);
		}
	};

	// 2-state aligned checkerboard
	HROT.prototype.nextGenerationAlignedCheckerboard2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationAlignedCheckerboard && this.engine.view.wasmEnabled) {
			WASM.nextGenerationAlignedCheckerboard2(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				leftX | 0,
				bottomY | 0,
				rightX | 0,
				topY | 0,
				xrange | 0,
				yrange | 0,
				LifeConstants.aliveStart
			);
		} else {
			this.nextGenerationCheckerBoth2(leftX, bottomY, rightX, topY, xrange, yrange, 0);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTAligned", timing, Controller.useWASM && Controller.wasmEnableNextGenerationAlignedCheckerboard && this.engine.view.wasmEnabled);
		}
	};


	// 2-state hexagonal
	HROT.prototype.nextGenerationHexagonal2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationHex && this.engine.view.wasmEnabled) {
			WASM.nextGenerationHexagonal2(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				LifeConstants.aliveStart
			);
		} else {
			this.nextGenerationHexagonal2JS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTHex", timing, Controller.useWASM && Controller.wasmEnableNextGenerationHex && this.engine.view.wasmEnabled);
		}
	}

	// 2-state hexagonal Javascript version
	HROT.prototype.nextGenerationHexagonal2JS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.hexHROT, leftX, bottomY, rightX, topY, xrange, yrange, 0)) {
			return;
		}

		// hexagonal
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			// for the first cell count the entire neighbourhood
			count = 0;
			for (j = -yrange; j < 0; j += 1) {
				colourRow = colourGrid[y + j];
				for (i = -xrange; i <= xrange + j; i += 1) {
					if (colourRow[x + i] >= aliveStart) {
						count += 1;
					}
				}
			}
			for (j = 0; j <= yrange; j += 1) {
				colourRow = colourGrid[y + j];
				for (i = -xrange + j; i <= xrange; i += 1) {
					if (colourRow[x + i] >= aliveStart) {
						count += 1;
					}
				}
			}
			countRow[x] = count;
			x += 1;

			// for the remaining rows subtract the left and add the right cells
			while (x <= rightX + xrange) {
				for (j = -yrange; j < 0; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x - xrange - 1] >= aliveStart) {
						count -= 1;
					}
					if (colourRow[x + xrange + j] >= aliveStart) {
						count += 1;
					}
				}
				for (j = 0; j <= yrange; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x - xrange + j - 1] >= aliveStart) {
						count -= 1;
					}
					if (colourRow[x + xrange] >= aliveStart) {
						count += 1;
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// 2-state saltire
	HROT.prototype.nextGenerationSaltire2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationSaltire && this.engine.view.wasmEnabled) {
			WASM.nextGenerationSaltire2(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				LifeConstants.aliveStart
			);
		} else {
			this.nextGenerationSaltire2JS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTSaltire", timing, Controller.useWASM && Controller.wasmEnableNextGenerationSaltire && this.engine.view.wasmEnabled);
		}
	};

	// 2-state saltire
	HROT.prototype.nextGenerationSaltire2JS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.saltireHROT, leftX, bottomY, rightX, topY, xrange, yrange, 0)) {
			return;
		}

		// saltire
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;
				for (j = 1; j <= yrange; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x - j] >= aliveStart) {
						count += 1;
					}
					if (colourRow[x + j] >= aliveStart) {
						count += 1;
					}
					colourRow = colourGrid[y - j];
					if (colourRow[x - j] >= aliveStart) {
						count += 1;
					}
					if (colourRow[x + j] >= aliveStart) {
						count += 1;
					}
				}
				colourRow = colourGrid[y];
				if (colourRow[x] >= aliveStart) {
					count += 1;
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// 2-state star
	HROT.prototype.nextGenerationStar2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationStar && this.engine.view.wasmEnabled) {
			WASM.nextGenerationStar2(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				LifeConstants.aliveStart
			);
		} else {
			this.nextGenerationStar2JS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTStar", timing, Controller.useWASM && Controller.wasmEnableNextGenerationStar && this.engine.view.wasmEnabled);
		}
	}

	// 2-state star Javascript
	HROT.prototype.nextGenerationStar2JS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.starHROT, leftX, bottomY, rightX, topY, xrange, yrange, 0)) {
			return;
		}

		// star
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;
				for (j = 1; j <= yrange; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x - j] >= aliveStart) {
						count += 1;
					}
					if (colourRow[x + j] >= aliveStart) {
						count += 1;
					}
					if (colourRow[x] >= aliveStart) {
						count += 1;
					}
					colourRow = colourGrid[y - j];
					if (colourRow[x - j] >= aliveStart) {
						count += 1;
					}
					if (colourRow[x + j] >= aliveStart) {
						count += 1;
					}
					if (colourRow[x] >= aliveStart) {
						count += 1;
					}
				}
				colourRow = colourGrid[y];
				for (i = -xrange; i <= xrange; i += 1) {
					if (colourRow[x + i] >= aliveStart) {
						count += 1;
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// 2-state cross
	HROT.prototype.nextGenerationCross2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationCross && this.engine.view.wasmEnabled) {
			WASM.nextGenerationCross2(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				LifeConstants.aliveStart
			);
		} else {
			this.nextGenerationCross2JS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTCross", timing, Controller.useWASM && Controller.wasmEnableNextGenerationCross && this.engine.view.wasmEnabled);
		}
	}

	// 2-state cross Javascript version
	HROT.prototype.nextGenerationCross2JS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @type {number} */ rowCount,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.crossHROT, leftX, bottomY, rightX, topY, xrange, yrange, 0)) {
			return;
		}

		// cross
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			// for the first cell count the entire neighbourhood
			count = 0;
			rowCount = 0;
			for (j = 1; j <= yrange; j += 1) {
				colourRow = colourGrid[y + j];
				if (colourRow[x] >= aliveStart) {
					count += 1;
				}
				colourRow = colourGrid[y - j];
				if (colourRow[x] >= aliveStart) {
					count += 1;
				}
			}
			colourRow = colourGrid[y];
			for (i = -xrange; i <= xrange; i += 1) {
				if (colourRow[x + i] >= aliveStart) {
					rowCount += 1;
				}
			}
			countRow[x] = count + rowCount;
			x += 1;

			// for remaining rows subtract the left and the right cells
			while (x <= rightX + xrange) {
				count = 0;
				for (j = 1; j <= yrange; j += 1) {
					if (colourGrid[y + j][x] >= aliveStart) {
						count += 1;
					}
					if (colourGrid[y - j][x] >= aliveStart) {
						count += 1;
					}
				}
				colourRow = colourGrid[y];
				if (colourRow[x - xrange - 1] >= aliveStart) {
					rowCount -= 1;
				}
				if (colourRow[x + xrange] >= aliveStart) {
					rowCount += 1;
				}
				countRow[x] = count + rowCount;
				x += 1;
			}
		}
	};

	// 2-state triangular
	HROT.prototype.nextGenerationTriangular2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationTriangular && this.engine.view.wasmEnabled) {
			WASM.nextGenerationTriangular2(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				LifeConstants.aliveStart
			);
		} else {
			this.nextGenerationTriangular2JS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTTriangular", timing, Controller.useWASM && Controller.wasmEnableNextGenerationTriangular && this.engine.view.wasmEnabled);
		}
	}

	// 2-state triangular Javascript version
	HROT.prototype.nextGenerationTriangular2JS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ k,
			/** @type {number} */ l,
			/** @type {number} */ count,
			/** @type {number} */ width,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// triangular
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;

			// for the first cell compute the whole neighbourhood
			count = 0;
			k = (x + y) & 1;
			if (k === 0) {
				width = yrange + 1;
				for (j = -yrange; j < 0; j += 1) {
					colourRow = colourGrid[y + j];
					for (i = -width; i < width; i += 2) {
						if (colourRow[x + i] >= aliveStart) {
							count += 1;
						}
						if (colourRow[x + i + 1] >= aliveStart) {
							count += 1;
						}
					}
					if (colourRow[x + i] >= aliveStart) {
						count += 1;
					}
					width += 1;
				}
				for (j = 0; j <= yrange; j += 1) {
					width -= 1;
					colourRow = colourGrid[y + j];
					for (i = -width; i < width; i += 2) {
						if (colourRow[x + i] >= aliveStart) {
							count += 1;
						}
						if (colourRow[x + i + 1] >= aliveStart) {
							count += 1;
						}
					}
					if (colourRow[x + i] >= aliveStart) {
						count += 1;
					}
				}
			} else {
				width = yrange;
				for (j = -yrange; j <= 0; j += 1) {
					colourRow = colourGrid[y + j];
					for (i = -width; i < width; i += 2) {
						if (colourRow[x + i] >= aliveStart) {
							count += 1;
						}
						if (colourRow[x + i + 1] >= aliveStart) {
							count += 1;
						}
					}
					if (colourRow[x + i] >= aliveStart) {
						count += 1;
					}
					width += 1;
				}
				for (j = 1; j <= yrange; j += 1) {
					width -= 1;
					colourRow = colourGrid[y + j];
					for (i = -width; i < width; i += 2) {
						if (colourRow[x + i] >= aliveStart) {
							count += 1;
						}
						if (colourRow[x + i + 1] >= aliveStart) {
							count += 1;
						}
					}
					if (colourRow[x + i] >= aliveStart) {
						count += 1;
					}
				}
			}
			countRow[x] = count;

			// for the remaining cells compute the edge differences
			x += 1;
			while (x <= rightX + xrange) {
				k = (x + y) & 1;
				if (k === 0) {
					l = yrange;
					for (j = -yrange; j < 0; j += 1) {
						colourRow = colourGrid[y + j];
						if (colourRow[x + l] >= aliveStart) {
							count += 1;
						}
						l += 1;
						if (colourRow[x + l] >= aliveStart) {
							count += 1;
						}
					}

					// j === 0 case
					colourRow = colourGrid[y];
					if (colourRow[x - l - 1] >= aliveStart) {
						count -= 1;
					}
					if (colourRow[x + l] >= aliveStart) {
						count += 1;
					}
					l += 1;

					for (j = 1; j <= yrange; j += 1) {
						l -= 1;
						colourRow = colourGrid[y + j];
						if (colourRow[x - l - 1] >= aliveStart) {
							count -= 1;
						}
						if (colourRow[x - l] >= aliveStart) {
							count -= 1;
						}
					}
				} else {
					l = yrange + 1;
					for (j = -yrange; j < 0; j += 1) {
						colourRow = colourGrid[y + j];
						if (colourRow[x - l - 1] >= aliveStart) {
							count -= 1;
						}
						if (colourRow[x - l] >= aliveStart) {
							count -= 1;
						}
						l += 1;
					}

					// j === 0 case
					l -= 1;
					colourRow = colourGrid[y];
					if (colourRow[x - l - 1] >= aliveStart) {
						count -= 1;
					}
					if (colourRow[x + l] >= aliveStart) {
						count += 1;
					}

					for (j = 1; j <= yrange; j += 1) {
						l -= 1;
						colourRow = colourGrid[y + j];
						if (colourRow[x + l] >= aliveStart) {
							count += 1;
						}
						if (colourRow[x + l + 1] >= aliveStart) {
							count += 1;
						}
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// 2-state gaussian
	HROT.prototype.nextGenerationGaussian2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationGaussian && this.engine.view.wasmEnabled) {
			WASM.nextGenerationGaussian2(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				leftX | 0, bottomY | 0,
				rightX | 0, topY | 0,
				xrange | 0, yrange | 0,
				LifeConstants.aliveStart
			);
		} else {
			this.nextGenerationGaussian2JS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTGaussian", timing, Controller.useWASM && Controller.wasmEnableNextGenerationGaussian && this.engine.view.wasmEnabled);
		}
	}

	// 2-state gaussian Javascript version
	HROT.prototype.nextGenerationGaussian2JS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ inc,
			/** @type {number} */ weight,
			/** @type {number} */ count,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// gaussian
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;
				for (j = -yrange; j < 0; j += 1) {
					inc = j + yrange + 1;
					weight = inc;
					colourRow = colourGrid[y + j];
					for (i = -xrange; i <= 0; i += 1) {
						if (colourRow[x + i] >= aliveStart) {
							count += weight;
						}
						weight += inc;
					}
					weight -= inc + inc;
					for (i = 1; i <= xrange; i += 1) {
						if (colourRow[x + i] >= aliveStart) {
							count += weight;
						}
						weight -= inc;
					}
					inc = j + yrange + 1;
					weight = inc;
					colourRow = colourGrid[y - j];
					for (i = -xrange; i <= 0; i += 1) {
						if (colourRow[x + i] >= aliveStart) {
							count += weight;
						}
						weight += inc;
					}
					weight -= inc + inc;
					for (i = 1; i <= xrange; i += 1) {
						if (colourRow[x + i] >= aliveStart) {
							count += weight;
						}
						weight -= inc;
					}
				}
				inc = xrange + 1;
				weight = inc;
				colourRow = colourGrid[y];
				for (i = -xrange; i <= 0; i += 1) {
					if (colourRow[x + i] >= aliveStart) {
						count += weight;
					}
					weight += inc;
				}
				weight -= inc + inc;
				for (i = 1; i <= xrange; i += 1) {
					if (colourRow[x + i] >= aliveStart) {
						count += weight;
					}
					weight -= inc;
				}
				if (colourRow[x] >= aliveStart) {
					count += 1;
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// 2-state shaped
	HROT.prototype.nextGenerationShaped2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationShaped && this.engine.view.wasmEnabled) {
			WASM.nextGenerationShaped2(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				this.widths.byteOffset | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				LifeConstants.aliveStart
			);
		} else {
			this.nextGenerationShaped2JS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTShaped", timing, Controller.useWASM && Controller.wasmEnableNextGenerationShaped && this.engine.view.wasmEnabled);
		}
	}

	// 2-state shaped Javascript version
	HROT.prototype.nextGenerationShaped2JS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @type {number} */ width,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Uint32Array} */ widths = this.widths,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.type, leftX, bottomY, rightX, topY, xrange, yrange, 0)) {
			return;
		}

		// L2, circular, or short range von Neumann
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			// for the first cell in the row count the entire neighborhood
			count = 0;
			for (j = -yrange; j <= yrange; j += 1) {
				width = widths[j + yrange];
				colourRow = colourGrid[y + j];
				for (i = -width; i < width; i += 2) {
					if (colourRow[x + i] >= aliveStart) {
						count += 1;
					}
					if (colourRow[x + i + 1] >= aliveStart) {
						count += 1;
					}
				}
				if (colourRow[x + i] >= aliveStart) {
					count += 1;
				}
			}
			countRow[x] = count;
			x += 1;

			// for the remaining rows subtract the left and add the right cells
			while (x <= rightX + xrange) {
				for (j = -yrange; j <= yrange; j += 1) {
					width = widths[j + yrange];
					colourRow = colourGrid[y + j];
					if (colourRow[x - width - 1] >= aliveStart) {
						count -= 1;
					}
					if (colourRow[x + width] >= aliveStart) {
						count += 1;
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// 2-state von Neumann small range
	HROT.prototype.nextGenerationVN2 = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @type {number} */ width,
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.vonNeumannHROT, leftX, bottomY, rightX, topY, xrange, yrange, 0)) {
			return;
		}

		// L2, circular, or short range von Neumann
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			// for the first cell in the row count the entire neighborhood
			count = 0;
			for (j = -yrange; j <= 0; j += 1) {
				width = j + yrange;
				colourRow = colourGrid[y + j];
				for (i = -width; i < width; i += 2) {
					if (colourRow[x + i] >= aliveStart) {
						count += 1;
					}
					if (colourRow[x + i + 1] >= aliveStart) {
						count += 1;
					}
				}
				if (colourRow[x + i] >= aliveStart) {
					count += 1;
				}
			}

			for (j = 1; j <= yrange; j += 1) {
				width = yrange - j;
				colourRow = colourGrid[y + j];
				for (i = -width; i < width; i += 2) {
					if (colourRow[x + i] >= aliveStart) {
						count += 1;
					}
					if (colourRow[x + i + 1] >= aliveStart) {
						count += 1;
					}
				}
				if (colourRow[x + i] >= aliveStart) {
					count += 1;
				}
			}
			countRow[x] = count;
			x += 1;

			// for the remaining rows subtract the left and add the right cells
			while (x <= rightX + xrange) {
				for (j = -yrange; j <= 0; j += 1) {
					width = j + yrange;
					colourRow = colourGrid[y + j];
					if (colourRow[x - width - 1] >= aliveStart) {
						count -= 1;
					}
					if (colourRow[x + width] >= aliveStart) {
						count += 1;
					}
				}

				for (j = 1; j <= yrange; j += 1) {
					width = yrange - j;
					colourRow = colourGrid[y + j];
					if (colourRow[x - width - 1] >= aliveStart) {
						count -= 1;
					}
					if (colourRow[x + width] >= aliveStart) {
						count += 1;
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// update the life grid region using HROT for 2 state patterns
	HROT.prototype.nextGenerationHROT2 = function(/** @type {boolean} */ useAlternate) {
		var	/** @type {number} */ x = 0,
			/** @type {number} */ y = 0,
			/** @type {number} */ i = 0,
			/** @type {number} */ j = 0,
			/** @type {number} */ leftX = this.engine.zoomBox.leftX,
			/** @type {number} */ rightX = this.engine.zoomBox.rightX,
			/** @type {number} */ bottomY = this.engine.zoomBox.bottomY,
			/** @type {number} */ topY = this.engine.zoomBox.topY,
			/** @const {number} */ xrange = this.xrange,
			/** @const {number} */ yrange = this.yrange,
			/** @const {Uint8Array} */ birthList = useAlternate ? this.altBirths : this.births,
			/** @const {Uint8Array} */ survivalList = useAlternate ? this.altSurvivals : this.survivals,
			/** @const {number} */ rx2 = xrange + xrange,
			/** @const {number} */ ry2 = yrange + yrange,
			/** @const {number} */ rxp1 = xrange + 1,
			/** @const {number} */ ryp1 = yrange + 1,
			/** @const {number} */ scount = this.scount,
			/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {Int32Array} */ rowCounts = this.rowCounts,
			/** @type {Uint8Array} */ comboList = useAlternate ? this.altComboList : this.comboList,
			/** @const {number} */ type = this.type,
			/** @const {number} */ maxGeneration = scount - 1,
			/** @type {number} */ count = 0,
			/** @type {number} */ minX = this.engine.width,
			/** @type {number} */ maxX = 0,
			/** @type {number} */ minY = this.engine.height,
			/** @type {number} */ maxY = 0,
			/** @type {number} */ minX1 = minX,
			/** @type {number} */ maxX1 = maxX,
			/** @type {number} */ minY1 = minY,
			/** @type {number} */ maxY1 = maxY,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid,
			/** @type {Array<Uint16Array>} */ colourTileHistoryGrid = this.engine.colourTileHistoryGrid,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Int32Array} */ countRowYpr = null,
			/** @type {Int32Array} */ countRowYmrp1 = null,
			/** @type {Uint16Array} */ colourTileRow = null,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Int32Array} */ prevCountRow = null,
			/** @const {number} */ bgWidth = this.engine.boundedGridWidth,
			/** @const {number} */ bgHeight = this.engine.boundedGridHeight,
			/** @type {number} */ gridLeftX = 0,
			/** @type {number} */ gridRightX = 0,
			/** @type {number} */ gridBottomY = 0,
			/** @type {number} */ gridTopY = 0,
			/** @type {number} */ population = 0,
			/** @type {number} */ births = 0,
			/** @type {number} */ deaths = 0,
			/** @type {number} */ state = 0,
			/** @type {number} */ xpr = 0,
			/** @type {number} */ xmrp1 = 0,
			/** @type {boolean} */ rowAlive = false,
			/** @type {boolean} */ colAlive = false,
			/** @type {boolean} */ liveRowAlive = false,
			/** @type {boolean} */ liveColAlive = false,
			/** @const {number} */ chunk = 8,  // must be the same as the unrolled loop!
			/** @const {number} */ aliveStart = LifeConstants.aliveStart,
			/** @const {number} */ deadMin = LifeConstants.deadMin,
			/** @type {number} */ aliveIndex = 0,
			/** @type {Uint16Array} */ colourLookup = this.engine.colourLookup16,
			/** @type {Uint8Array} */ colUsed = this.colUsed,
			/** @type {number} */ im1 = 0,
			/** @type {number} */ im2 = 0,
			/** @type {number} */ iprm1 = 0,
			/** @type {number} */ imrm1 = 0,
			/** @type {number} */ imrm2 = 0,
			/** @type {number} */ ipminrow = 0,
			/** @type {number} */ ipr = 0,
			/** @type {number} */ jpr = 0,
			/** @type {number} */ jmr = 0,
			/** @type {number} */ jpmincol = 0,
			/** @type {boolean} */ useRandom = this.useRandom,
			/** @type {Random} */ myRand = this.myRand,
			/** @type {Float32Array} */ birthChances = this.birthChances,
			/** @type {Float32Array} */ survivalChances = this.survivalChances,
			/** @type {Float32Array} */ immunityChances = this.immunityChances,
			/** @type {Int32Array} */ countRowIm1 = null,
			/** @type {Int32Array} */ countRowIm2 = null,
			/** @type {Int32Array} */ countRowIpr = null,
			/** @type {Int32Array} */ countRowIprm1 = null,
			/** @type {Int32Array} */ countRowImrm1 = null,
			/** @type {Int32Array} */ countRowImrm2 = null;

		// check for bounded grid
		if (this.engine.boundedGridType !== -1) {
			// get grid extent
			gridLeftX = Math.round((this.engine.width - bgWidth) / 2);
			gridBottomY = Math.round((this.engine.height - bgHeight) / 2);
			gridRightX = gridLeftX + bgWidth - 1;
			gridTopY = gridBottomY + bgHeight - 1;

			// if B0 then process every cell
			if (birthList[0] === 255) {
				leftX = gridLeftX + xrange;
				rightX = gridRightX - xrange;
				topY = gridTopY - yrange;
				bottomY = gridBottomY + yrange;
			}

			// check if the bounded grid is a torus
			if (this.engine.boundedGridType === 1) {
				// extend range if needed for wrap
				if (leftX - gridLeftX < xrange) {
					rightX = gridRightX;
				}
				if (gridRightX - rightX < xrange) {
					leftX = gridLeftX;
				}
				if (gridTopY - topY < yrange) {
					bottomY = gridBottomY;
				}
				if (bottomY - gridBottomY < yrange) {
					topY = gridTopY;
				}

				timing = performance.now();

				if (Controller.useWASM && Controller.wasmEnableWrapTorusHROT && this.engine.view.wasmEnabled) {
					WASM.wrapTorusHROT(
						colourGrid.whole.byteOffset | 0,
						colourGrid[0].length | 0,
						gridLeftX | 0,
						gridBottomY | 0,
						gridRightX | 0,
						gridTopY | 0,
						xrange | 0,
						yrange | 0
					);
				} else {
					this.wrapTorusHROT(gridLeftX, gridBottomY, gridRightX, gridTopY);
				}

				if (Controller.wasmTiming) {
					timing = performance.now() - timing;
					this.engine.view.menuManager.updateTimingItem("wrapTorusHROT", timing, Controller.useWASM && Controller.wasmEnableWrapTorusHROT && this.engine.view.wasmEnabled);
				}
			}

			// check if the bounded grid is a plane and there are just 2 states
			if (this.engine.boundedGridType === 0 && maxGeneration === 1) {
				// clear bounded grid cells since they have value 255
				// they will be replaced before rendering
				this.engine.drawBoundedGridBorder(colourGrid, 0);
			}

			// fit to bounded grid
			if (leftX - gridLeftX < xrange) {
				leftX = gridLeftX + xrange;
			}
			if (gridRightX - rightX < xrange) {
				rightX = gridRightX - xrange;
			}
			if (gridTopY - topY < yrange) {
				topY = gridTopY - yrange;
			}
			if (bottomY - gridBottomY < yrange) {
				bottomY = gridBottomY + yrange;
			}

			if (type === this.manager.mooreHROT) {
				leftX -= rx2;
				bottomY -= ry2;
				rightX += rx2;
				topY += ry2;
			} else {
				if (type === this.manager.vonNeumannHROT && xrange > this.rangeVN) {
					leftX -= xrange;
					bottomY -= yrange;
					rightX += xrange;
					topY += yrange;
				}
			}
		}

		// compute counts for given neighborhood
		if (type === this.manager.mooreHROT) {

			var t = performance.now();

			// temporarily expand bounding box
			leftX -= rx2;
			bottomY -= ry2;
			rightX += rx2;
			topY += ry2;

			var timing = performance.now();

			if (Controller.useWASM && Controller.wasmEnableClearTopAndLeft && this.engine.view.wasmEnabled) {
				WASM.clearTopAndLeft(
					counts.whole.byteOffset | 0, counts[0].length | 0,
					bottomY | 0, topY | 0, leftX | 0, rightX | 0,
					ry2 | 0, rx2 | 0
				);
			} else {
				// put zeros in top 2*range rows
				for (y = bottomY; y < bottomY + ry2; y += 1) {
					counts[y].fill(0, leftX, rightX + 1);
				}

				// put zeros in left 2*range columns
				for (y = bottomY + ry2; y <= topY; y += 1) {
					counts[y].fill(0, leftX, leftX + rx2 + 1);
				}
			}

			if (Controller.wasmTiming) {
				timing = performance.now() - timing;
				this.engine.view.menuManager.updateTimingItem("clearTopAndLeft", timing, Controller.useWASM && Controller.wasmEnableClearTopAndLeft && this.engine.view.wasmEnabled);
			}

			// calculate cumulative counts for each column
			timing = performance.now();

			if (Controller.useWASM && Controller.wasmEnableHROTCounts && this.engine.view.wasmEnabled) {
				WASM.cumulativeMooreCounts2(
					counts.whole.byteOffset | 0,
					colourGrid.whole.byteOffset | 0,
					(bottomY + ry2) | 0,
					(leftX + rx2) | 0,
					topY | 0,
					rightX | 0,
					aliveStart | 0,
					counts[0].length | 0,
					colourGrid[0].length | 0
				);
			} else {
				prevCountRow = counts[bottomY + ry2 - 1];
				for (y = bottomY + ry2; y <= topY; y += 1) {
					countRow = counts[y];
					colourRow = colourGrid[y];
					count = 0;
					x = leftX + rx2;
					while (x + chunk <= rightX) {
						// unrolled loop must match chunk value (alive cells have bit 6 set)
						count += colourRow[x] >> 6;
						countRow[x] = prevCountRow[x] + count;
						x += 1;
						count += colourRow[x] >> 6;
						countRow[x] = prevCountRow[x] + count;
						x += 1;
						count += colourRow[x] >> 6;
						countRow[x] = prevCountRow[x] + count;
						x += 1;
						count += colourRow[x] >> 6;
						countRow[x] = prevCountRow[x] + count;
						x += 1;
						count += colourRow[x] >> 6;
						countRow[x] = prevCountRow[x] + count;
						x += 1;
						count += colourRow[x] >> 6;
						countRow[x] = prevCountRow[x] + count;
						x += 1;
						count += colourRow[x] >> 6;
						countRow[x] = prevCountRow[x] + count;
						x += 1;
						count += colourRow[x] >> 6;
						countRow[x] = prevCountRow[x] + count;
						x += 1;
					}
					while (x <= rightX) {
						count += colourRow[x] >> 6;
						countRow[x] = prevCountRow[x] + count;
						x += 1;
					}
					prevCountRow = countRow;
				}
			}

			if (Controller.wasmTiming) {
				timing = performance.now() - timing;
				this.engine.view.menuManager.updateTimingItem("cumulativeCounts", timing, Controller.useWASM && Controller.wasmEnableHROTCounts && this.engine.view.wasmEnabled);
			}

			// restore limits
			leftX += xrange;
			bottomY += yrange;
			rightX -= xrange;
			topY -= yrange;

			if (this.engine.boundedGridType !== -1) {
				leftX += rx2;
				bottomY += ry2;
				rightX -= rx2;
				topY -= ry2;
			}

			var t1 = performance.now();
			t = t1 - t;

			// calculate final neighborhood counts and update cells

			// process bottom left cell
			state = colourGrid[bottomY][leftX];
			count = counts[bottomY + yrange][leftX + xrange];
			aliveIndex = 0;
			if (state < aliveStart) {
				// this cell is dead
				if (birthList[count] === 255) {
					if (useRandom) {
						if (myRand.random() >= birthChances[count]) {
							// new cell is born
							births += 1;
							aliveIndex = 128;
						}
					} else {
						// new cell is born
						births += 1;
						aliveIndex = 128;
					}
				}
			} else {
				// this cell is alive
				if (survivalList[count] === 0) {
					if (useRandom) {
						// check for immunity
						if (myRand.random() >= immunityChances[count]) {
							// this cell survives
							aliveIndex = 128;
						} else {
							deaths += 1;
						}
					} else {
						// cell dies
						deaths += 1;
					}
				} else {
					// cell survives
					if (useRandom) {
						if (myRand.random() >= survivalChances[count]) {
							// this cell survives
							aliveIndex = 128;
						} else {
							// cell dies
							deaths += 1;
						}
					} else {
						aliveIndex = 128;
					}
				}
			}

			// update the cell
			state = colourLookup[state + aliveIndex];
			colourGrid[bottomY][leftX] = state;
			if (state > deadMin) {
				colUsed[leftX] |= 1;
				minY = bottomY;
				maxY = bottomY;
				colourTileHistoryGrid[bottomY >> 4][leftX >> 8] |= (1 << (~(leftX >> 4) & 15));
				if (state >= aliveStart) {
					population += 1;
					colUsed[leftX] |= 2;
					minY1 = bottomY;
					maxY1 = bottomY;
				}
			}

			// process remainder of bottom row (bottom left cell was done above)
			rowAlive = false;
			liveRowAlive = false;
			countRow = counts[bottomY + yrange];
			prevCountRow = counts[bottomY + yrange];
			colourRow = colourGrid[bottomY];
			colourTileRow = colourTileHistoryGrid[bottomY >> 4];

			// check for non-deterministic algo
			if (useRandom) {
				// non-deterministic version
				for (x = leftX + 1; x <= rightX; x += 1) {
					state = colourRow[x];
					count = countRow[x + xrange] - prevCountRow[x - rxp1];
					aliveIndex = 0;
					if (state < aliveStart) {
						// this cell is dead
						if (birthList[count] === 255) {
							if (myRand.random() >= birthChances[count]) {
								// new cell is born
								births += 1;
								aliveIndex = 128;
							}
						}
					} else {
						// this cell is alive
						if (survivalList[count] === 0) {
							// check for immunity
							if (myRand.random() >= immunityChances[count]) {
								// this cell survives
								aliveIndex = 128;
							} else {
								// cell dies
								deaths += 1;
							}
						} else {
							// cell survives
							if (myRand.random() >= survivalChances[count]) {
								// this cell survives
								aliveIndex = 128;
							} else {
								// cell dies
								deaths += 1;
							}
						}
					}

					// update the cell
					state = colourLookup[state + aliveIndex];
					colourRow[x] = state;
					if (state > deadMin) {
						colUsed[x] |= 1;
						rowAlive = true;
						colourTileRow[x >> 8] |= (1 << (~(x >> 4) & 15));
						if (state >= aliveStart) {
							population += 1;
							colUsed[x] |= 2;
							liveRowAlive = true;
						}
					}
				}
			} else {
				// deterministic version
				for (x = leftX + 1; x <= rightX; x += 1) {
					state = colourRow[x];
					count = countRow[x + xrange] - prevCountRow[x - rxp1];
					aliveIndex = 0;
					if (state < aliveStart) {
						// this cell is dead
						if (birthList[count] === 255) {
							// new cell is born
							births += 1;
							aliveIndex = 128;
						}
					} else {
						// this cell is alive
						if (survivalList[count] === 0) {
							// cell dies
							deaths += 1;
						} else {
							aliveIndex = 128;
						}
					}

					// update the cell
					state = colourLookup[state + aliveIndex];
					colourRow[x] = state;
					if (state > deadMin) {
						colUsed[x] |= 1;
						rowAlive = true;
						colourTileRow[x >> 8] |= (1 << (~(x >> 4) & 15));
						if (state >= aliveStart) {
							population += 1;
							colUsed[x] |= 2;
							liveRowAlive = true;
						}
					}
				}
			}

			if (rowAlive) {
				minY = bottomY;
				maxY = bottomY;
			}
			if (liveRowAlive) {
				minY1 = bottomY;
				maxY1 = bottomY;
			}

			// process remainder of left column (bottom left cell was done above)
			colAlive = false;
			liveColAlive = false;
			xpr = leftX + xrange;
			for (y = bottomY + 1; y <= topY; y += 1) {
				state = colourGrid[y][leftX];
				count = counts[y + yrange][xpr] - counts[y - ryp1][xpr];
				aliveIndex = 0;
				if (state < aliveStart) {
					// this cell is dead
					if (birthList[count] === 255) {
						if (useRandom) {
							if (myRand.random() >= birthChances[count]) {
								// new cell is born
								births += 1;
								aliveIndex = 128;
							}
						} else {
							// new cell is born
							births += 1;
							aliveIndex = 128;
						}
					}
				} else {
					// this cell is alive
					if (survivalList[count] === 0) {
						if (useRandom) {
							if (myRand.random() >= immunityChances[count]) {
								// this cell survives
								aliveIndex = 128;
							} else {
								deaths += 1;
							}
						} else {
							// cell dies
							deaths += 1;
						}
					} else {
						// cell survives
						if (useRandom) {
							if (myRand.random() >= survivalChances[count]) {
								// this cell survives
								aliveIndex = 128;
							} else {
								// cell dies
								deaths += 1;
							}
						} else {
							aliveIndex = 128;
						}
					}
				}

				// update the cell
				state = colourLookup[state + aliveIndex];
				colourGrid[y][leftX] = state;
				if (state > deadMin) {
					if (y < minY) {
						minY = y;
					}
					if (y > maxY) {
						maxY = y;
					}
					colAlive = true;
					colourTileHistoryGrid[y >> 4][leftX >> 8] |= (1 << (~(leftX >> 4) & 15));
					if (state >= aliveStart) {
						population += 1;
						if (y < minY1) {
							minY1 = y;
						}
						if (y > maxY1) {
							maxY1 = y;
						}
						liveColAlive = true;
					}
				}
			}
			if (colAlive) {
				colUsed[leftX] |= 1;
			}
			if (liveColAlive) {
				colUsed[leftX] |= 2;
			}

			timing = performance.now();

			// compute the rest of the grid
			if (Controller.useWASM && Controller.wasmEnableNextGenerationHROTMoore && this.engine.view.wasmEnabled && !useRandom) {
				WASM.nextGenerationHROTMoore2(
					colourGrid.whole.byteOffset | 0, colourGrid[0].length | 0,
					colourTileHistoryGrid.whole.byteOffset | 0, colourTileHistoryGrid[0].length | 0,
					counts.whole.byteOffset | 0, counts[0].length | 0,
					useAlternate ? (this.altComboList.byteOffset | 0) : (this.comboList.byteOffset | 0),
					colUsed.byteOffset | 0,
					bottomY | 0, leftX | 0, topY | 0, rightX | 0,
					xrange | 0, yrange | 0,
					aliveStart | 0, this.engine.agePenMax() | 0, this.engine.historyPenStart() | 0, deadMin | 0, this.engine.historyPenSnap() | 0,
					this.sharedBuffer.byteOffset | 0,
					minY | 0, maxY | 0,
					minY1 | 0, maxY1 | 0,
					population | 0, births | 0, deaths
				);

				minY = this.sharedBuffer[0];
				maxY = this.sharedBuffer[1];
				minY1 = this.sharedBuffer[2];
				maxY1 = this.sharedBuffer[3];
				population = this.sharedBuffer[4];
				births = this.sharedBuffer[5];
				deaths = this.sharedBuffer[6];
			} else {
				this.resetRowStats();
				for (y = bottomY + 1; y <= topY; y += 1) {
					colourRow = colourGrid[y];
					colourTileRow = colourTileHistoryGrid[y >> 4];
					countRowYpr = counts[y + yrange];
					countRowYmrp1 = counts[y - ryp1];
					xpr = leftX + 1 + xrange;
					xmrp1 = leftX + 1 - rxp1;
					rowAlive = false;
					liveRowAlive = false;

					// check for non-deterministic algo
					if (useRandom) {
						// non-deterministic version
						for (x = leftX + 1; x <= rightX; x += 1) {
							state = colourRow[x];
							count = countRowYpr[xpr] +
								countRowYmrp1[xmrp1] -
								countRowYpr[xmrp1] -
								countRowYmrp1[xpr];
							aliveIndex = 0;
							if (state < aliveStart) {
								// this cell is dead
								if (birthList[count] === 255) {
									if (myRand.random() >= birthChances[count]) {
										// new cell is born
										aliveIndex = 128;
										births += 1;
									}
								}
							} else {
								// this cell is alive
								if (survivalList[count] === 0) {
									// check for immunity
									if (myRand.random() >= immunityChances[count]) {
										// this cell survives
										aliveIndex = 128;
									} else {
										// cell dies
										deaths += 1;
									}
								} else {
									// cell survives
									if (myRand.random() >= survivalChances[count]) {
										// this cell survives
										aliveIndex = 128;
									} else {
										// cell dies
										deaths += 1;
									}
								}
							}

							// update the cell
							state = colourLookup[state + aliveIndex];
							colourRow[x] = state;
							if (state > deadMin) {
								rowAlive = true;
								colourTileRow[x >> 8] |= (1 << (~(x >> 4) & 15));
								colUsed[x] |= 1;
								if (state >= aliveStart) {
									population += 1;
									liveRowAlive = true;
									colUsed[x] |= 2;
								}
							}
							xpr += 1;
							xmrp1 += 1;
						}
					} else {
						// deterministic version
						for (x = leftX + 1; x <= rightX; x += 1) {
							rowCounts[x] = countRowYpr[x + xrange] +
								countRowYmrp1[x - rxp1] -
								countRowYpr[x - rxp1] -
								countRowYmrp1[x + xrange];
						}
						this.updateRow2(y, rowCounts, 0, leftX + 1, rightX, comboList);
					}

					if (rowAlive) {
						if (y < minY) {
							minY = y;
						}
						if (y > maxY) {
							maxY = y;
						}
					}
					if (liveRowAlive) {
						if (y < minY1) {
							minY1 = y;
						}
						if (y > maxY1) {
							maxY1 = y;
						}
					}
				}

				if (!useRandom) {
					// add the statistics from updating rows of cells
					population += this.rowPopulation;
					births += this.rowBirths;
					deaths += this.rowDeaths;
					minX = Math.min(minX, this.rowMinX);
					maxX = Math.max(maxX, this.rowMaxX);
					minY = Math.min(minY, this.rowMinY);
					maxY = Math.max(maxY, this.rowMaxY);
					minX1 = Math.min(minX1, this.rowMinX1);
					maxX1 = Math.max(maxX1, this.rowMaxX1);
					minY1 = Math.min(minY1, this.rowMinY1);
					maxY1 = Math.max(maxY1, this.rowMaxY1);
				}
			}

			if (Controller.wasmTiming) {
				timing = performance.now() - timing;
				this.engine.view.menuManager.updateTimingItem("nextHROTMoore", timing, Controller.useWASM && Controller.wasmEnableNextGenerationHROTMoore && this.engine.view.wasmEnabled);
			}

			// update min and max column from array
			for (x = leftX; x <= rightX; x += 1) {
				if (colUsed[x]) {
					if (x < minX) {
						minX = x;
					}
					if (x > maxX) {
						maxX = x;
					}
					if ((colUsed[x] & 2) !== 0) {
						if (x < minX1) {
							minX1 = x;
						}
						if (x > maxX1) {
							maxX1 = x;
						}
					}
					colUsed[x] = 0;
				}
			}

			t1 = performance.now() - t1;
			//console.log(t.toFixed(2), t1.toFixed(2));

			// save statistics
			this.engine.population = population;
			this.engine.births = births;
			this.engine.deaths = deaths;

			// don't update bounding box if zero population
			if (population > 0) {
				this.engine.zoomBox.leftX = minX;
				this.engine.zoomBox.rightX = maxX;
				this.engine.zoomBox.bottomY = minY;
				this.engine.zoomBox.topY = maxY;
				this.engine.HROTBox.leftX = minX1;
				this.engine.HROTBox.rightX = maxX1;
				this.engine.HROTBox.bottomY = minY1;
				this.engine.HROTBox.topY = maxY1;
			}
		} else {
			if (type === this.manager.vonNeumannHROT && xrange > this.rangeVN) {
				// set variables to use in getCount
				leftX -= xrange;
				rightX += xrange;
				bottomY -= yrange;
				topY += yrange;
				if (this.engine.boundedGridType === -1) {
					leftX -= xrange;
					rightX += xrange;
					bottomY -= yrange;
					topY += yrange;
				}
				this.nrows = topY - bottomY + 1;
				this.ncols = rightX - leftX + 1;
				this.ccht = (this.nrows + (this.ncols - 1) / 2) | 0;
				this.halfccwd = (this.ncols / 2) | 0;

				var timing = performance.now();

				// calculate cumulative counts in top left corner of colcounts
				if (Controller.useWASM && Controller.wasmEnableHROTCounts && this.engine.view.wasmEnabled) {
					WASM.cumulativeVNCounts2(
						this.engine.height | 0,
						this.ccht | 0,
						this.ncols | 0,
						this.nrows | 0,
						bottomY | 0,
						leftX | 0,
						aliveStart | 0,
						this.halfccwd | 0,
						counts.whole.byteOffset | 0,
						colourGrid.whole.byteOffset | 0,
						counts[0].length | 0,
						colourGrid[0].length | 0
					);
				} else {
					for (i = 0; i < this.ccht; i += 1) {
						if (i + bottomY < this.engine.height) {
							countRow = counts[i];
							colourRow = colourGrid[i + bottomY];
							im1 = i - 1;
							im2 = im1 - 1;
							countRowIm1 = counts[im1];
							countRowIm2 = counts[im2];
							for (j = 0; j <= this.ncols; j += 1) {
								countRow[j] = this.getCount2(im1, j - 1, countRowIm1) + this.getCount2(im1, j + 1, countRowIm1) - this.getCount2(im2, j, countRowIm2);
								if (i < this.nrows) {
									if (colourRow[j + leftX] >= aliveStart) {
										countRow[j] += 1;
									}
								}
							}
						}
					}
				}

				if (Controller.wasmTiming) {
					timing = performance.now() - timing;
					this.engine.view.menuManager.updateTimingItem("cumulativeCounts", timing, Controller.useWASM && Controller.wasmEnableHROTCounts && this.engine.view.wasmEnabled);
				}

				timing = performance.now();

				// calculate final neighborhood counts and update the corresponding cells in the grid
				if (Controller.useWASM && Controller.wasmEnableNextGenerationHROTVN && this.engine.view.wasmEnabled && !useRandom) {
					WASM.nextGenerationHROTVN2(
						colourGrid.whole.byteOffset | 0, colourGrid[0].length | 0,
						colourTileHistoryGrid.whole.byteOffset | 0, colourTileHistoryGrid[0].length | 0,
						counts.whole.byteOffset | 0, counts[0].length | 0,
						useAlternate ? (this.altComboList.byteOffset | 0) : (this.comboList.byteOffset | 0),
						bottomY | 0, leftX | 0,
						xrange | 0, yrange | 0,
						this.nrows | 0, this.ncols | 0,
						aliveStart | 0, this.engine.agePenMax() | 0, this.engine.historyPenStart() | 0, deadMin | 0, this.engine.historyPenSnap() | 0,
						this.ccht | 0, this.halfccwd | 0,
						this.sharedBuffer.byteOffset | 0,
						minX | 0, maxX | 0, minY | 0, maxY | 0,
						minX1 | 0, maxX1 | 0, minY1 | 0, maxY1 | 0,
						population | 0, births | 0, deaths | 0
					);

					minX = this.sharedBuffer[0];
					maxX = this.sharedBuffer[1];
					minY = this.sharedBuffer[2];
					maxY = this.sharedBuffer[3];
					minX1 = this.sharedBuffer[4];
					maxX1 = this.sharedBuffer[5];
					minY1 = this.sharedBuffer[6];
					maxY1 = this.sharedBuffer[7];
					population = this.sharedBuffer[8];
					births = this.sharedBuffer[9];
					deaths = this.sharedBuffer[10];
				} else {
					this.resetRowStats();
					for (i = yrange; i < this.nrows - yrange; i += 1) {
						im1 = i - 1;
						countRowIm1 = counts[im1];
						ipr = i + yrange;
						countRowIpr = counts[ipr];
						iprm1 = ipr - 1;
						countRowIprm1 = counts[iprm1];
						imrm1 = i - yrange - 1;
						countRowImrm1 = counts[imrm1];
						imrm2 = imrm1 - 1;
						countRowImrm2 = counts[imrm2];
						ipminrow = i + bottomY;
						colourRow = colourGrid[ipminrow];
						colourTileRow = colourTileHistoryGrid[ipminrow >> 4];
						rowAlive = false;
						liveRowAlive = false;

						// check for non-deterministic algo
						if (useRandom) {
							// non-deterministic version
							for (j = xrange; j < this.ncols - xrange; j += 1) {
								jpr = j + xrange;
								jmr = j - xrange;
								count = this.getCount2(ipr , j, countRowIpr)   - this.getCount2(im1 , jpr + 1, countRowIm1) - this.getCount2(im1 , jmr - 1, countRowIm1) + this.getCount2(imrm2 , j, countRowImrm2) +
										this.getCount2(iprm1 , j, countRowIprm1) - this.getCount2(im1 , jpr, countRowIm1)     - this.getCount2(im1 , jmr, countRowIm1)     + this.getCount2(imrm1 , j, countRowImrm1);
								jpmincol = j + leftX;
								state = colourRow[jpmincol];
								aliveIndex = 0;
								if (state < aliveStart) {
									if (birthList[count] === 255) {
										if (myRand.random() >= birthChances[count]) {
											// new cell is born
											aliveIndex = 128;
											births += 1;
										}
									}
								} else {
									// this cell is alive
									if (survivalList[count] === 0) {
										// check for immunity
										if (myRand.random() >= immunityChances[count]) {
											// this cell survives
											aliveIndex = 128;
										} else {
											// cell dies
											deaths += 1;
										}
									} else {
										// cell survivces
										if (myRand.random() >= survivalChances[count]) {
											// this cell survives
											aliveIndex = 128;
										} else {
											// cell dies
											deaths += 1;
										}
									}
								}

								// update the cell
								state = colourLookup[state + aliveIndex];
								colourRow[jpmincol] = state;
								if (state > deadMin) {
									if (jpmincol < minX) {
										minX = jpmincol;
									}
									if (jpmincol > maxX) {
										maxX = jpmincol;
									}
									rowAlive = true;
									colourTileRow[jpmincol >> 8] |= (1 << (~(jpmincol >> 4) & 15));
									if (state >= aliveStart) {
										population += 1;
										liveRowAlive = true;
										if (jpmincol < minX1) {
											minX1 = jpmincol;
										}
										if (jpmincol > maxX1) {
											maxX1 = jpmincol;
										}
									}
								}
							}
						} else {
							// deterministic version
							for (j = xrange; j < this.ncols - xrange; j += 1) {
								jpr = j + xrange;
								jmr = j - xrange;
								rowCounts[j] = this.getCount2(ipr , j, countRowIpr)   - this.getCount2(im1 , jpr + 1, countRowIm1) - this.getCount2(im1 , jmr - 1, countRowIm1) + this.getCount2(imrm2 , j, countRowImrm2) +
										this.getCount2(iprm1 , j, countRowIprm1) - this.getCount2(im1 , jpr, countRowIm1)     - this.getCount2(im1 , jmr, countRowIm1)     + this.getCount2(imrm1 , j, countRowImrm1);
							}
							this.updateRow2(ipminrow, rowCounts, -leftX, xrange + leftX, this.ncols - xrange - 1 + leftX, comboList);
						}

						if (rowAlive) {
							if (ipminrow < minY) {
								minY = ipminrow;
							}
							if (ipminrow > maxY) {
								maxY = ipminrow;
							}
						}
						if (liveRowAlive) {
							if (ipminrow < minY1) {
								minY1 = ipminrow;
							}
							if (ipminrow > maxY1) {
								maxY1 = ipminrow;
							}
						}
					}

					if (!useRandom) {
						// add the statistics from updating rows of cells
						population += this.rowPopulation;
						births += this.rowBirths;
						deaths += this.rowDeaths;
						minX = Math.min(minX, this.rowMinX);
						maxX = Math.max(maxX, this.rowMaxX);
						minY = Math.min(minY, this.rowMinY);
						maxY = Math.max(maxY, this.rowMaxY);
						minX1 = Math.min(minX1, this.rowMinX1);
						maxX1 = Math.max(maxX1, this.rowMaxX1);
						minY1 = Math.min(minY1, this.rowMinY1);
						maxY1 = Math.max(maxY1, this.rowMaxY1);
					}
				}

				if (Controller.wasmTiming) {
					timing = performance.now() - timing;
					this.engine.view.menuManager.updateTimingItem("nextHROTvN", timing, Controller.useWASM && Controller.wasmEnableNextGenerationHROTVN && this.engine.view.wasmEnabled);
				}

				// save statistics
				this.engine.population = population;
				this.engine.births = births;
				this.engine.deaths = deaths;

				// don't update bounding box if zero population
				if (population > 0) {
					this.engine.zoomBox.leftX = minX;
					this.engine.zoomBox.rightX = maxX;
					this.engine.zoomBox.bottomY = minY;
					this.engine.zoomBox.topY = maxY;
					this.engine.HROTBox.leftX = minX1;
					this.engine.HROTBox.rightX = maxX1;
					this.engine.HROTBox.bottomY = minY1;
					this.engine.HROTBox.topY = maxY1;
				}
			} else {
				// determine neighbourhood type
				switch (type) {
					case this.manager.cornerEdgeHROT:
						// corner/edge
						this.nextGenerationCornerEdge2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.asteriskHROT:
						// asterisk
						this.nextGenerationAsterisk2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.tripodHROT:
						// tripod
						this.nextGenerationTripod2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.weightedHROT:
						// weighted
						this.nextGenerationWeighted2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.customHROT:
						// custom
						this.nextGenerationCustom2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.hashHROT:
						// hash
						this.nextGenerationHash2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.checkerHROT:
						// checkerboard
						this.nextGenerationCheckerboard2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.alignedCheckerHROT:
						// aligned checkerboard
						this.nextGenerationAlignedCheckerboard2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.hexHROT:
						// hexagonal
						this.nextGenerationHexagonal2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.saltireHROT:
						// saltire
						this.nextGenerationSaltire2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.starHROT:
						// star
						this.nextGenerationStar2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.crossHROT:
						// cross
						this.nextGenerationCross2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.triangularHROT:
						// triangular
						this.nextGenerationTriangular2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.gaussianHROT:
						// gaussian
						this.nextGenerationGaussian2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.vonNeumannHROT:
						// short range von Neumann
						this.nextGenerationVN2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					default:
						// L2 or circular
						this.nextGenerationShaped2(leftX, bottomY, rightX, topY, xrange, yrange);
						break;
				}
			}
		}

		// adjust range if using bounded grid
		if (this.engine.boundedGridType !== -1) {
			if (leftX < gridLeftX + xrange) {
				leftX = gridLeftX + xrange;
			}
			if (rightX > gridRightX - xrange) {
				rightX = gridRightX - xrange;
			}
			if (bottomY < gridBottomY + yrange) {
				bottomY = gridBottomY + yrange;
			}
			if (topY > gridTopY - yrange) {
				topY = gridTopY - yrange;
			}
		}

		// compute next generation from counts if not Moore which was done above
		if (type !== this.manager.mooreHROT && !(type === this.manager.vonNeumannHROT && xrange > this.rangeVN)) {
			this.updateGridFromCountsHROT(leftX, bottomY, rightX, topY, useAlternate);
		}

		// check if there is a Torus bounded grid
		if (this.engine.boundedGridType === 1) {
			timing = performance.now();

			// clear outside
			if (Controller.useWASM && Controller.wasmEnableHROTClear && this.engine.view.wasmEnabled) {
				WASM.clearHROTOutside(
					colourGrid.whole.byteOffset | 0, colourGrid[0].length | 0,
					gridLeftX | 0, gridBottomY | 0, gridRightX | 0, gridTopY | 0,
					xrange | 0, yrange | 0
				);
			} else {
				this.clearHROTOutside(gridLeftX, gridBottomY, gridRightX, gridTopY);
			}

			// compute population
			population = 0;
			leftX = this.engine.zoomBox.leftX;
			rightX = this.engine.zoomBox.rightX;
			bottomY = this.engine.zoomBox.bottomY;
			topY = this.engine.zoomBox.topY;
			for (y = bottomY; y <= topY; y += 1) {
				colourRow = colourGrid[y];
				for (x = leftX; x <= rightX; x += 1) {
					state = colourRow[x];
					if (state >= aliveStart) {
						population += 1;
					}
				}
			}
			this.engine.population = population;

			if (Controller.wasmTiming) {
				timing = performance.now() - timing;
				this.engine.view.menuManager.updateTimingItem("clearHROTOutside", timing, Controller.useWASM && Controller.wasmEnableHROTClear && this.engine.view.wasmEnabled);
			}
		}
	};


	// N-state corner/edge
	HROT.prototype.nextGenerationCornerEdgeN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationCornerEdge && this.engine.view.wasmEnabled) {
			WASM.nextGenerationCornerEdgeN(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0,
				this.cornerRange | 0,
				this.edgeRange | 0
			);
		} else {
			this.nextGenerationCornerEdgeNJS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTCorner", timing, Controller.useWASM && Controller.wasmEnableNextGenerationCornerEdge && this.engine.view.wasmEnabled);
		}
	}

	// n-state corner/edge Javascript version
	HROT.prototype.nextGenerationCornerEdgeNJS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ count,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @const {number} */ cornerRange = this.cornerRange,
			/** @const {number} */ edgeRange = this.edgeRange,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// corner/edge
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;

				// corners
				colourRow = colourGrid[y - cornerRange];
				if (colourRow[x - cornerRange] === maxGenState) {
					count += 1;
				}
				if (colourRow[x + cornerRange] === maxGenState) {
					count += 1;
				}
				colourRow = colourGrid[y + cornerRange];
				if (colourRow[x - cornerRange] === maxGenState) {
					count += 1;
				}
				if (colourRow[x + cornerRange] === maxGenState) {
					count += 1;
				}

				// edges
				if (colourGrid[y - edgeRange][x] === maxGenState) {
					count += 1;
				}
				if (colourGrid[y + edgeRange][x] === maxGenState) {
					count += 1;
				}
				colourRow = colourGrid[y];
				if (colourRow[x - edgeRange] === maxGenState) {
					count += 1;
				}
				if (colourRow[x + edgeRange] === maxGenState) {
					count += 1;
				}

				if (colourRow[x] === maxGenState) {
					count += 1;
				}

				// save count
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// N-state asterisk
	HROT.prototype.nextGenerationAsteriskN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationAsterisk && this.engine.view.wasmEnabled) {
			WASM.nextGenerationAsteriskN(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0
			);
		} else {
			this.nextGenerationAsteriskNJS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTAsterisk", timing, Controller.useWASM && Controller.wasmEnableNextGenerationAsterisk && this.engine.view.wasmEnabled);
		}
	}

	// n-state asterisk Javascript version
	HROT.prototype.nextGenerationAsteriskNJS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.asteriskHROT, leftX, bottomY, rightX, topY, xrange, yrange, maxGenState)) {
			return;
		}

		// asterisk
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;
				for (j = -yrange; j < 0; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x] === maxGenState) {
						count += 1;
					}
					if (colourRow[x + j] === maxGenState) {
						count += 1;
					}
				}
				colourRow = colourGrid[y];
				for (i = -xrange; i <= xrange; i += 1) {
					if (colourRow[x + i] === maxGenState) {
						count += 1;
					}
				}
				for (j = 1; j <= xrange; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x] === maxGenState) {
						count += 1;
					}
					if (colourRow[x + j] === maxGenState) {
						count += 1;
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// N-state tripod
	HROT.prototype.nextGenerationTripodN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationTripod && this.engine.view.wasmEnabled) {
			WASM.nextGenerationTripodN(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0
			);
		} else {
			this.nextGenerationTripodNJS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTTripod", timing, Controller.useWASM && Controller.wasmEnableNextGenerationTripod && this.engine.view.wasmEnabled);
		}
	}

	// n-state tripod Javscript version
	HROT.prototype.nextGenerationTripodNJS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.tripodHROT, leftX, bottomY, rightX, topY, xrange, yrange, maxGenState)) {
			return;
		}

		// tripod
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;
				for (j = -yrange; j < 0; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x] === maxGenState) {
						count += 1;
					}
				}
				colourRow = colourGrid[y];
				for (i = -xrange; i <= 0; i += 1) {
					if (colourRow[x + i] === maxGenState) {
						count += 1;
					}
				}
				for (j = 1; j <= xrange; j += 1) {
					if (colourGrid[y + j][x + j] === maxGenState) {
						count += 1;
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// N-state weighted
	HROT.prototype.nextGenerationWeightedN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationWeighted && this.engine.view.wasmEnabled) {
			if (this.weightedStates === null) {
				// no weighted states
				WASM.nextGenerationWeightedN(
					this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
					this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
					this.weightedNeighbourhood.byteOffset | 0, this.weightedNeighbourhood.length | 0,
					leftX | 0, bottomY | 0,
					rightX | 0, topY | 0,
					xrange | 0, yrange | 0,
					(this.engine.multiNumStates + this.engine.historyStates - 1) | 0,
					this.isTriangular
				);
			} else {
				// weighted states
				WASM.nextGenerationWeightedStatesN(
					this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
					this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
					this.weightedNeighbourhood.byteOffset | 0, this.weightedNeighbourhood.length | 0,
					this.weightedStates.byteOffset | 0,
					leftX | 0, bottomY | 0,
					rightX | 0, topY | 0,
					xrange | 0, yrange | 0,
					(this.engine.multiNumStates + this.engine.historyStates - 1) | 0,
					this.isTriangular
				);
			}
		} else {
			this.nextGenerationWeightedNJS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTWeighted", timing, Controller.useWASM && Controller.wasmEnableNextGenerationWeighted && this.engine.view.wasmEnabled);
		}
	}

	// create the lookup from colour to state weight for [R]Generations (each state has its own weight, history and boundary
	// cells have the dead state's weight)
	/** @returns {Uint8Array} */
	HROT.prototype.createStateWeights = function(/** @type {number} */ maxGenState) {
		var	/** @type {Uint8Array} */ result = new Uint8Array(256),
			/** @type {number} */ i = 0;

		for (i = 0; i < 256; i += 1) {
			result[i] = this.weightedStates[i > maxGenState ? 0 : maxGenState + 1 - i];
		}

		return result;
	};

	// n-state weighted Javascript version
	HROT.prototype.nextGenerationWeightedNJS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ k,
			/** @type {number} */ l,
			/** @type {number} */ count,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Uint8Array} */ stateWeights = null,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// weighted
		if (this.weightedStates === null) {
			// no weighted states
			if (!this.countNeighbours4(this.manager.weightedHROT, leftX, bottomY, rightX, topY, xrange, yrange, maxGenState)) {
				for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
					countRow = counts[y];
					x = leftX - xrange;
					while (x <= rightX + xrange) {
						if (this.isTriangular && (((x + y) & 1) !== 0)) {
							l = -(xrange + xrange + 1);
							k = this.weightedNeighbourhood.length + l;
							l += l;
						} else {
							k = 0;
							l = 0;
						}
						count = 0;
						for (j = -yrange; j <= yrange; j += 1) {
							colourRow = colourGrid[y + j];
							for (i = -xrange; i <= xrange; i += 1) {
								if (colourRow[x + i] === maxGenState) {
									count += this.weightedNeighbourhood[k];
								}
								k += 1;
							}
							k += l;
						}
						countRow[x] = count;
						x += 1;
					}
				}
			}
		} else {
			// weighted states
			if (xrange === 1 && yrange === 1 && !this.isTriangular) {
				this.nextGenerationWeightedGenerations(bottomY, topY, leftX, rightX, xrange);
			} else {
				stateWeights = this.createStateWeights(maxGenState);
				for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
					countRow = counts[y];
					x = leftX - xrange;
					while (x <= rightX + xrange) {
						if (this.isTriangular && (((x + y) & 1) !== 0)) {
							l = -(xrange + xrange + 1);
							k = this.weightedNeighbourhood.length + l;
							l += l;
						} else {
							k = 0;
							l = 0;
						}
						count = 0;
						for (j = -yrange; j <= yrange; j += 1) {
							colourRow = colourGrid[y + j];
							for (i = -xrange; i <= xrange; i += 1) {
								count += this.weightedNeighbourhood[k] * stateWeights[colourRow[x + i]];
								k += 1;
							}
							k += l;
						}
						countRow[x] = count;
						x += 1;
					}
				}
			}
		}
	};

	// N-state custom
	HROT.prototype.nextGenerationCustomN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationCustom && this.engine.view.wasmEnabled) {
			WASM.nextGenerationCustomN(
				this.counts.whole.byteOffset | 0,
				this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				this.neighbourList.byteOffset | 0, this.neighbourList.length | 0,
				leftX | 0, bottomY | 0,
				rightX | 0, topY | 0,
				xrange | 0, yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0,
				this.isTriangular
			);
		} else {
			this.nextGenerationCustomNJS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTCustom", timing, Controller.useWASM && Controller.wasmEnableNextGenerationCustom && this.engine.view.wasmEnabled);
		}
	}

	// n-state custom Javascript version
	HROT.prototype.nextGenerationCustomNJS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ k,
			/** @type {number} */ l,
			/** @type {number} */ count,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Int16Array} */ neighbourList = this.neighbourList,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.customHROT, leftX, bottomY, rightX, topY, xrange, yrange, maxGenState)) {
			return;
		}

		// custom
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;
				j = 0;
				while (j < neighbourList.length) {
					// get the row number
					i = neighbourList[j];
					if (this.isTriangular && (((x + y) & 1) === 0)) {
						i = -i;
					}
					j += 1;
					colourRow = colourGrid[y + i];

					// get the count of items in the row
					k = neighbourList[j];
					j += 1;
					for (l = j; l < j + k; l += 1) {
						if (colourRow[x + neighbourList[l]] === maxGenState) {
							count += 1;
						}
					}
					j += k;
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// N-state hash
	HROT.prototype.nextGenerationHashN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationHash && this.engine.view.wasmEnabled) {
			WASM.nextGenerationHashN(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0
			);
		} else {
			this.nextGenerationHashNJS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTHash", timing, Controller.useWASM && Controller.wasmEnableNextGenerationHash && this.engine.view.wasmEnabled);
		}
	}

	// n-state hash Javascript version
	HROT.prototype.nextGenerationHashNJS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @type {number} */ rowCount,
			/** @type {number} */ rowCount2,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.hashHROT, leftX, bottomY, rightX, topY, xrange, yrange, maxGenState)) {
			return;
		}

		// hash
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			// for the first cell count the entire neighbourhood
			count = 0;
			rowCount = 0;
			rowCount2 = 0;
			for (j = -yrange; j <= yrange; j += 1) {
				colourRow = colourGrid[y + j];
				if (j === 1) {
					for (i = -xrange; i <= xrange; i += 1) {
						if (colourRow[x + i] === maxGenState) {
							rowCount += 1;
						}
					}
				} else {
					if (j === -1) {
						for (i = -xrange; i <= xrange; i += 1) {
							if (colourRow[x + i] === maxGenState) {
								rowCount2 += 1;
							}
						}
					} else {
						if (colourRow[x - 1] === maxGenState) {
							count += 1;
						}
						if (colourRow[x + 1] === maxGenState) {
							count += 1;
						}
					}
				}
			}
			if (colourGrid[y][x] === maxGenState) {
				count += 1;
			}
			countRow[x] = count + rowCount + rowCount2;
			x += 1;

			// handle remaining rows
			while (x <= rightX + xrange) {
				count = 0;
				for (j = -yrange; j <= yrange; j += 1) {
					colourRow = colourGrid[y + j];
					if (j === 1) {
						if (colourRow[x - xrange - 1] === maxGenState) {
							rowCount -= 1;
						}
						if (colourRow[x + xrange] === maxGenState) {
							rowCount += 1;
						}
					} else {
						if (j === -1) {
							if (colourRow[x - xrange - 1] === maxGenState) {
								rowCount2 -= 1;
							}
							if (colourRow[x + xrange] === maxGenState) {
								rowCount2 += 1;
							}
						} else {
							if (colourRow[x - 1] === maxGenState) {
								count += 1;
							}
							if (colourRow[x + 1] === maxGenState) {
								count += 1;
							}
						}
					}
				}
				// check for survival
				if (colourGrid[y][x] === maxGenState) {
					count += 1;
				}
				countRow[x] = count + rowCount + rowCount2;
				x += 1;
			}
		}
	};

	// n-state checkerboard or aligned checkerboard
	HROT.prototype.nextGenerationCheckerBothN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange, /** @type {number} */ start) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @type {number} */ count2,
			/** @type {number} */ offset,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4((start === 1 ? this.manager.checkerHROT : this.manager.alignedCheckerHROT), leftX, bottomY, rightX, topY, xrange, yrange, maxGenState)) {
			return;
		}

		// checkerboard
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;

			// for the first two cells in a row count the entire neighbourhood
			count = 0;
			offset = start;
			for (j = -yrange; j <= yrange; j += 1) {
				colourRow = colourGrid[y + j];
				for (i = -xrange + offset; i <= xrange - offset; i += 2) {
					if (colourRow[x + i] === maxGenState) {
						count += 1;
					}
				}
				offset = 1 - offset;
			}

			// check for survival
			if (start === 1) {
				if (colourGrid[y][x] === maxGenState) {
					count += 1;
				}
			}
			countRow[x] = count;
			x += 1;

			// check if there are two cells in the row
			if (x <= rightX + xrange) {
				count2 = 0;
				offset = start;
				for (j = -yrange; j <= yrange; j += 1) {
					colourRow = colourGrid[y + j];
					for (i = -xrange + offset; i <= xrange - offset; i += 2) {
						if (colourRow[x + i] === maxGenState) {
							count2 += 1;
						}
					}
					offset = 1 - offset;
				}

				// check for survival
				if (start === 1) {
					if (colourGrid[y][x] === maxGenState) {
						count2 += 1;
					}
				}
				countRow[x] = count2;
				x += 1;

				// for the remaining cell pairs on the row subtract the left and add the right cells
				while (x <= rightX + xrange) {
					offset = start;
					for (j = -yrange; j <= yrange; j += 1) {
						colourRow = colourGrid[y + j];
						if (colourRow[x - xrange + offset - 2] === maxGenState) {
							count -= 1;
						}
						if (colourRow[x + xrange - offset] === maxGenState) {
							count += 1;
						}
						offset = 1 - offset;
					}

					// check for survival
					if (start === 1) {
						if (colourGrid[y][x - 2] === maxGenState) {
							count -= 1;
						}
						if (colourGrid[y][x] === maxGenState) {
							count += 1;
						}
					}
					countRow[x] = count;
					x += 1;

					if (x <= rightX + xrange) {
						offset = start;
						for (j = -yrange; j <= yrange; j += 1) {
							colourRow = colourGrid[y + j];
							if (colourRow[x - xrange + offset - 2] === maxGenState) {
								count2 -= 1;
							}
							if (colourRow[x + xrange - offset] === maxGenState) {
								count2 += 1;
							}
							offset = 1 - offset;
						}

						// check for survival
						if (start === 1) {
							if (colourGrid[y][x - 2] === maxGenState) {
								count2 -= 1;
							}
							if (colourGrid[y][x] === maxGenState) {
								count2 += 1;
							}
						}
						countRow[x] = count2;
						x += 1;
					}
				}
			}
		}
	};

	// N-state checkerboard
	HROT.prototype.nextGenerationCheckerboardN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationCheckerboard && this.engine.view.wasmEnabled) {
			WASM.nextGenerationCheckerboardN(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				leftX | 0,
				bottomY | 0,
				rightX | 0,
				topY | 0,
				xrange | 0,
				yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0
			);
		} else {
			this.nextGenerationCheckerBothN(leftX, bottomY, rightX, topY, xrange, yrange, 1);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTChecker", timing, Controller.useWASM && Controller.wasmEnableNextGenerationCheckerboard && this.engine.view.wasmEnabled);
		}
	};

	// N-state aligned checkerboard
	HROT.prototype.nextGenerationAlignedCheckerboardN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationAlignedCheckerboard && this.engine.view.wasmEnabled) {
			WASM.nextGenerationAlignedCheckerboardN(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				leftX | 0,
				bottomY | 0,
				rightX | 0,
				topY | 0,
				xrange | 0,
				yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0
			);
		} else {
			this.nextGenerationCheckerBothN(leftX, bottomY, rightX, topY, xrange, yrange, 0);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTAligned", timing, Controller.useWASM && Controller.wasmEnableNextGenerationAlignedCheckerboard && this.engine.view.wasmEnabled);
		}
	};

	// N-state hexagonal
	HROT.prototype.nextGenerationHexagonalN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationHex && this.engine.view.wasmEnabled) {
			WASM.nextGenerationHexagonalN(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0
			);
		} else {
			this.nextGenerationHexagonalNJS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTHex", timing, Controller.useWASM && Controller.wasmEnableNextGenerationHex && this.engine.view.wasmEnabled);
		}
	}

	// n-state hexagonal Javascript version
	HROT.prototype.nextGenerationHexagonalNJS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.hexHROT, leftX, bottomY, rightX, topY, xrange, yrange, maxGenState)) {
			return;
		}

		// hexagonal
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			// for the first cell count the entire neighbourhood
			count = 0;
			for (j = -yrange; j < 0; j += 1) {
				colourRow = colourGrid[y + j];
				for (i = -xrange; i <= xrange + j; i += 1) {
					if (colourRow[x + i] === maxGenState) {
						count += 1;
					}
				}
			}
			for (j = 0; j <= yrange; j += 1) {
				colourRow = colourGrid[y + j];
				for (i = -xrange + j; i <= xrange; i += 1) {
					if (colourRow[x + i] === maxGenState) {
						count += 1;
					}
				}
			}
			countRow[x] = count;
			x += 1;

			// for the remaining rows subtract the left and add the right cells
			while (x <= rightX + xrange) {
				for (j = -yrange; j < 0; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x - xrange - 1] === maxGenState) {
						count -= 1;
					}
					if (colourRow[x + xrange + j] === maxGenState) {
						count += 1;
					}
				}
				for (j = 0; j <= yrange; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x - xrange + j - 1] === maxGenState) {
						count -= 1;
					}
					if (colourRow[x + xrange] === maxGenState) {
						count += 1;
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// 2-state saltire
	HROT.prototype.nextGenerationSaltireN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationSaltire && this.engine.view.wasmEnabled) {
			WASM.nextGenerationSaltireN(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0
			);
		} else {
			this.nextGenerationSaltireNJS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTSaltire", timing, Controller.useWASM && Controller.wasmEnableNextGenerationSaltire && this.engine.view.wasmEnabled);
		}
	};

	// n-state saltire Javascript version
	HROT.prototype.nextGenerationSaltireNJS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Int32Array} */ countRow = null,
			colourRow = null,
			colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.saltireHROT, leftX, bottomY, rightX, topY, xrange, yrange, maxGenState)) {
			return;
		}

		// saltire
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;
				for (j = 1; j <= yrange; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x - j] === maxGenState) {
						count += 1;
					}
					if (colourRow[x + j] === maxGenState) {
						count += 1;
					}
					colourRow = colourGrid[y - j];
					if (colourRow[x - j] === maxGenState) {
						count += 1;
					}
					if (colourRow[x + j] === maxGenState) {
						count += 1;
					}
				}
				colourRow = colourGrid[y];
				if (colourRow[x] === maxGenState) {
					count += 1;
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// N-state star
	HROT.prototype.nextGenerationStarN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationStar && this.engine.view.wasmEnabled) {
			WASM.nextGenerationStarN(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0
			);
		} else {
			this.nextGenerationStarNJS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTStar", timing, Controller.useWASM && Controller.wasmEnableNextGenerationStar && this.engine.view.wasmEnabled);
		}
	}

	// n-state star Javascript version
	HROT.prototype.nextGenerationStarNJS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.starHROT, leftX, bottomY, rightX, topY, xrange, yrange, maxGenState)) {
			return;
		}

		// star
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;
				for (j = 1; j <= yrange; j += 1) {
					colourRow = colourGrid[y + j];
					if (colourRow[x - j] === maxGenState) {
						count += 1;
					}
					if (colourRow[x + j] === maxGenState) {
						count += 1;
					}
					if (colourRow[x] === maxGenState) {
						count += 1;
					}
					colourRow = colourGrid[y - j];
					if (colourRow[x - j] === maxGenState) {
						count += 1;
					}
					if (colourRow[x + j] === maxGenState) {
						count += 1;
					}
					if (colourRow[x] === maxGenState) {
						count += 1;
					}
				}
				colourRow = colourGrid[y];
				for (i = -xrange; i <= xrange; i += 1) {
					if (colourRow[x + i] === maxGenState) {
						count += 1;
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// N-state cross
	HROT.prototype.nextGenerationCrossN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationCross && this.engine.view.wasmEnabled) {
			WASM.nextGenerationCrossN(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0
			);
		} else {
			this.nextGenerationCrossNJS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTCross", timing, Controller.useWASM && Controller.wasmEnableNextGenerationCross && this.engine.view.wasmEnabled);
		}
	}

	// n-state cross Javascript version
	HROT.prototype.nextGenerationCrossNJS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @type {number} */ rowCount,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.crossHROT, leftX, bottomY, rightX, topY, xrange, yrange, maxGenState)) {
			return;
		}

		// cross
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			// for the first cell count the entire neighbourhood
			count = 0;
			rowCount = 0;
			for (j = 1; j <= yrange; j += 1) {
				colourRow = colourGrid[y + j];
				if (colourRow[x] === maxGenState) {
					count += 1;
				}
				colourRow = colourGrid[y - j];
				if (colourRow[x] === maxGenState) {
					count += 1;
				}
			}
			colourRow = colourGrid[y];
			for (i = -xrange; i <= xrange; i += 1) {
				if (colourRow[x + i] === maxGenState) {
					rowCount += 1;
				}
			}
			countRow[x] = count + rowCount;
			x += 1;

			// for remaining rows subtract the left and the right cells
			while (x <= rightX + xrange) {
				count = 0;
				for (j = 1; j <= yrange; j += 1) {
					if (colourGrid[y + j][x] === maxGenState) {
						count += 1;
					}
					if (colourGrid[y - j][x] === maxGenState) {
						count += 1;
					}
				}
				colourRow = colourGrid[y];
				if (colourRow[x - xrange - 1] === maxGenState) {
					rowCount -= 1;
				}
				if (colourRow[x + xrange] === maxGenState) {
					rowCount += 1;
				}
				countRow[x] = count + rowCount;
				x += 1;
			}
		}
	};

	// N-state triangular
	HROT.prototype.nextGenerationTriangularN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationTriangular && this.engine.view.wasmEnabled) {
			WASM.nextGenerationTriangularN(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0
			);
		} else {
			this.nextGenerationTriangularNJS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTTriangular", timing, Controller.useWASM && Controller.wasmEnableNextGenerationTriangular && this.engine.view.wasmEnabled);
		}
	}

	// n-state triangular Javascript version
	HROT.prototype.nextGenerationTriangularNJS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ k,
			/** @type {number} */ l,
			/** @type {number} */ count,
			/** @type {number} */ width,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// triangular
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;

			// for the first cell compute the whole neighbourhood
			count = 0;
			k = (x + y) & 1;
			if (k === 0) {
				width = yrange + 1;
				for (j = -yrange; j < 0; j += 1) {
					colourRow = colourGrid[y + j];
					for (i = -width; i < width; i += 2) {
						if (colourRow[x + i] === maxGenState) {
							count += 1;
						}
						if (colourRow[x + i + 1] === maxGenState) {
							count += 1;
						}
					}
					if (colourRow[x + i] === maxGenState) {
						count += 1;
					}
					width += 1;
				}
				for (j = 0; j <= yrange; j += 1) {
					width -= 1;
					colourRow = colourGrid[y + j];
					for (i = -width; i < width; i += 2) {
						if (colourRow[x + i] === maxGenState) {
							count += 1;
						}
						if (colourRow[x + i + 1] === maxGenState) {
							count += 1;
						}
					}
					if (colourRow[x + i] === maxGenState) {
						count += 1;
					}
				}
			} else {
				width = yrange;
				for (j = -yrange; j <= 0; j += 1) {
					colourRow = colourGrid[y + j];
					for (i = -width; i < width; i += 2) {
						if (colourRow[x + i] === maxGenState) {
							count += 1;
						}
						if (colourRow[x + i + 1] === maxGenState) {
							count += 1;
						}
					}
					if (colourRow[x + i] === maxGenState) {
						count += 1;
					}
					width += 1;
				}
				for (j = 1; j <= yrange; j += 1) {
					width -= 1;
					colourRow = colourGrid[y + j];
					for (i = -width; i < width; i += 2) {
						if (colourRow[x + i] === maxGenState) {
							count += 1;
						}
						if (colourRow[x + i + 1] === maxGenState) {
							count += 1;
						}
					}
					if (colourRow[x + i] === maxGenState) {
						count += 1;
					}
				}
			}
			countRow[x] = count;

			// for the remaining cells compute the edge differences
			x += 1;
			while (x <= rightX + xrange) {
				k = (x + y) & 1;
				if (k === 0) {
					l = yrange;
					for (j = -yrange; j < 0; j += 1) {
						colourRow = colourGrid[y + j];
						if (colourRow[x + l] === maxGenState) {
							count += 1;
						}
						l += 1;
						if (colourRow[x + l] === maxGenState) {
							count += 1;
						}
					}

					// j === 0 case
					colourRow = colourGrid[y];
					if (colourRow[x - l - 1] === maxGenState) {
						count -= 1;
					}
					if (colourRow[x + l] === maxGenState) {
						count += 1;
					}
					l += 1;

					for (j = 1; j <= yrange; j += 1) {
						l -= 1;
						colourRow = colourGrid[y + j];
						if (colourRow[x - l - 1] === maxGenState) {
							count -= 1;
						}
						if (colourRow[x - l] === maxGenState) {
							count -= 1;
						}
					}
				} else {
					l = yrange + 1;
					for (j = -yrange; j < 0; j += 1) {
						colourRow = colourGrid[y + j];
						if (colourRow[x - l - 1] === maxGenState) {
							count -= 1;
						}
						if (colourRow[x - l] === maxGenState) {
							count -= 1;
						}
						l += 1;
					}

					// j === 0 case
					l -= 1;
					colourRow = colourGrid[y];
					if (colourRow[x - l - 1] === maxGenState) {
						count -= 1;
					}
					if (colourRow[x + l] === maxGenState) {
						count += 1;
					}

					for (j = 1; j <= yrange; j += 1) {
						l -= 1;
						colourRow = colourGrid[y + j];
						if (colourRow[x + l] === maxGenState) {
							count += 1;
						}
						if (colourRow[x + l + 1] === maxGenState) {
							count += 1;
						}
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// N-state gaussian
	HROT.prototype.nextGenerationGaussianN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationGaussian && this.engine.view.wasmEnabled) {
			WASM.nextGenerationGaussianN(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				leftX | 0, bottomY | 0,
				rightX | 0, topY | 0,
				xrange | 0, yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0
			);
		} else {
			this.nextGenerationGaussianNJS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTGaussian", timing, Controller.useWASM && Controller.wasmEnableNextGenerationGaussian && this.engine.view.wasmEnabled);
		}
	}

	// n-state gaussian Javascript version
	HROT.prototype.nextGenerationGaussianNJS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ inc,
			/** @type {number} */ weight,
			/** @type {number} */ count,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// gaussian
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			while (x <= rightX + xrange) {
				count = 0;
				for (j = -yrange; j < 0; j += 1) {
					inc = j + yrange + 1;
					weight = inc;
					colourRow = colourGrid[y + j];
					for (i = -xrange; i <= 0; i += 1) {
						if (colourRow[x + i] === maxGenState) {
							count += weight;
						}
						weight += inc;
					}
					weight -= inc + inc;
					for (i = 1; i <= xrange; i += 1) {
						if (colourRow[x + i] === maxGenState) {
							count += weight;
						}
						weight -= inc;
					}
					inc = j + yrange + 1;
					weight = inc;
					colourRow = colourGrid[y - j];
					for (i = -xrange; i <= 0; i += 1) {
						if (colourRow[x + i] === maxGenState) {
							count += weight;
						}
						weight += inc;
					}
					weight -= inc + inc;
					for (i = 1; i <= xrange; i += 1) {
						if (colourRow[x + i] === maxGenState) {
							count += weight;
						}
						weight -= inc;
					}
				}
				inc = xrange + 1;
				weight = inc;
				colourRow = colourGrid[y];
				for (i = -xrange; i <= 0; i += 1) {
					if (colourRow[x + i] === maxGenState) {
						count += weight;
					}
					weight += inc;
				}
				weight -= inc + inc;
				for (i = 1; i <= xrange; i += 1) {
					if (colourRow[x + i] === maxGenState) {
						count += weight;
					}
					weight -= inc;
				}
				if (colourRow[x] === maxGenState) {
					count += 1;
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// N-state shaped
	HROT.prototype.nextGenerationShapedN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {number} */ timing = performance.now();

		if (Controller.useWASM && Controller.wasmEnableNextGenerationShaped && this.engine.view.wasmEnabled) {
			WASM.nextGenerationShapedN(
				this.counts.whole.byteOffset | 0, this.counts[0].length | 0,
				this.engine.colourGrid.whole.byteOffset | 0, this.engine.colourGrid[0].length | 0,
				this.widths.byteOffset | 0,
				bottomY | 0,
				topY | 0,
				leftX | 0,
				rightX | 0,
				xrange | 0,
				yrange | 0,
				(this.engine.multiNumStates + this.engine.historyStates - 1) | 0
			);
		} else {
			this.nextGenerationShapedNJS(leftX, bottomY, rightX, topY, xrange, yrange);
		}

		if (Controller.wasmTiming) {
			timing = performance.now() - timing;
			this.engine.view.menuManager.updateTimingItem("nextHROTShaped", timing, Controller.useWASM && Controller.wasmEnableNextGenerationShaped && this.engine.view.wasmEnabled);
		}
	}

	// n-state shaped Javascript version
	HROT.prototype.nextGenerationShapedNJS = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @type {number} */ width,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Uint32Array} */ widths = this.widths,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.type, leftX, bottomY, rightX, topY, xrange, yrange, maxGenState)) {
			return;
		}

		// L2, circular, or short range von Neumann
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			// for the first cell in the row count the entire neighborhood
			count = 0;
			for (j = -yrange; j <= yrange; j += 1) {
				width = widths[j + yrange];
				colourRow = colourGrid[y + j];
				for (i = -width; i < width; i += 2) {
					if (colourRow[x + i] === maxGenState) {
						count += 1;
					}
					if (colourRow[x + i + 1] === maxGenState) {
						count += 1;
					}
				}
				if (colourRow[x + i] === maxGenState) {
					count += 1;
				}
			}
			countRow[x] = count;
			x += 1;

			// for the remaining rows subtract the left and add the right cells
			while (x <= rightX + xrange) {
				for (j = -yrange; j <= yrange; j += 1) {
					width = widths[j + yrange];
					colourRow = colourGrid[y + j];
					if (colourRow[x - width - 1] === maxGenState) {
						count -= 1;
					}
					if (colourRow[x + width] === maxGenState) {
						count += 1;
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// n-state von Neumann small range
	HROT.prototype.nextGenerationVNN = function(/** @type {number} */ leftX, /** @type {number} */ bottomY, /** @type {number} */ rightX, /** @type {number} */ topY, /** @type {number} */ xrange, /** @type {number} */ yrange) {
		var	/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {number} */ x,
			/** @type {number} */ y,
			/** @type {number} */ i,
			/** @type {number} */ j,
			/** @type {number} */ count,
			/** @type {number} */ width,
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid;

		// count 4 cells at a time if possible
		if (this.countNeighbours4(this.manager.vonNeumannHROT, leftX, bottomY, rightX, topY, xrange, yrange, maxGenState)) {
			return;
		}

		// L2, circular, or short range von Neumann
		for (y = bottomY - yrange; y <= topY + yrange; y += 1) {
			countRow = counts[y];
			x = leftX - xrange;
			// for the first cell in the row count the entire neighborhood
			count = 0;
			for (j = -yrange; j <= 0; j += 1) {
				width = j + yrange;
				colourRow = colourGrid[y + j];
				for (i = -width; i < width; i += 2) {
					if (colourRow[x + i] === maxGenState) {
						count += 1;
					}
					if (colourRow[x + i + 1] === maxGenState) {
						count += 1;
					}
				}
				if (colourRow[x + i] === maxGenState) {
					count += 1;
				}
			}

			for (j = 1; j <= yrange; j += 1) {
				width = yrange - j;
				colourRow = colourGrid[y + j];
				for (i = -width; i < width; i += 2) {
					if (colourRow[x + i] === maxGenState) {
						count += 1;
					}
					if (colourRow[x + i + 1] === maxGenState) {
						count += 1;
					}
				}
				if (colourRow[x + i] === maxGenState) {
					count += 1;
				}
			}
			countRow[x] = count;
			x += 1;

			// for the remaining rows subtract the left and add the right cells
			while (x <= rightX + xrange) {
				for (j = -yrange; j <= 0; j += 1) {
					width = j + yrange;
					colourRow = colourGrid[y + j];
					if (colourRow[x - width - 1] === maxGenState) {
						count -= 1;
					}
					if (colourRow[x + width] === maxGenState) {
						count += 1;
					}
				}

				for (j = 1; j <= yrange; j += 1) {
					width = yrange - j;
					colourRow = colourGrid[y + j];
					if (colourRow[x - width - 1] === maxGenState) {
						count -= 1;
					}
					if (colourRow[x + width] === maxGenState) {
						count += 1;
					}
				}
				countRow[x] = count;
				x += 1;
			}
		}
	};

	// update the life grid region using HROT for >2 state patterns
	HROT.prototype.nextGenerationHROTN = function(/** @type {boolean} */ useAlternate) {
		var	/** @type {number} */ x = 0,
			/** @type {number} */ y = 0,
			/** @type {number} */ i = 0,
			/** @type {number} */ j = 0,
			/** @type {number} */ leftX = this.engine.zoomBox.leftX,
			/** @type {number} */ rightX = this.engine.zoomBox.rightX,
			/** @type {number} */ bottomY = this.engine.zoomBox.bottomY,
			/** @type {number} */ topY = this.engine.zoomBox.topY,
			/** @type {number} */ xrange = this.xrange,
			/** @type {number} */ yrange = this.yrange,
			// deal with alternate rules
			/** @type {Uint8Array} */ birthList = useAlternate ? this.altBirths : this.births,
			/** @type {Uint8Array} */ survivalList = useAlternate ? this.altSurvivals : this.survivals,
			/** @const {number} */ rx2 = xrange + xrange,
			/** @const {number} */ ry2 = yrange + yrange,
			/** @const {number} */ rxp1 = xrange + 1,
			/** @const {number} */ ryp1 = yrange + 1,
			/** @type {Array<Int32Array>} */ counts = this.counts,
			/** @type {Int32Array} */ rowCounts = this.rowCounts,
			/** @type {Uint8Array} */ comboList = useAlternate ? this.altComboList : this.comboList,
			/** @const {number} */ type = this.type,
			/** @type {number} */ count = 0,
			/** @type {number} */ minX = this.engine.width,
			/** @type {number} */ maxX = 0,
			/** @type {number} */ minY = this.engine.height,
			/** @type {number} */ maxY = 0,
			/** @type {number} */ minX1 = minX,
			/** @type {number} */ maxX1 = maxX,
			/** @type {number} */ minY1 = minY,
			/** @type {number} */ maxY1 = maxY,
			/** @type {Array<Uint8Array>} */ colourGrid = this.engine.colourGrid,
			/** @type {Array<Uint16Array>} */ colourTileHistoryGrid = this.engine.colourTileHistoryGrid,
			/** @type {Uint8Array} */ colourRow = null,
			/** @type {Int32Array} */ countRowYpr = null,
			/** @type {Int32Array} */ countRowYmrp1 = null,
			/** @type {Uint16Array} */ colourTileRow = null,
			/** @type {Int32Array} */ countRow = null,
			/** @type {Int32Array} */ prevCountRow = null,
			/** @const {number} */ bgWidth = this.engine.boundedGridWidth,
			/** @const {number} */ bgHeight = this.engine.boundedGridHeight,
			/** @type {number} */ gridLeftX = 0,
			/** @type {number} */ gridRightX = 0,
			/** @type {number} */ gridBottomY = 0,
			/** @type {number} */ gridTopY = 0,
			/** @type {number} */ population = 0,
			/** @type {number} */ births = 0,
			/** @type {number} */ deaths = 0,
			/** @type {number} */ state = 0,
			/** @type {number} */ xpr = 0,
			/** @type {number} */ xmrp1 = 0,
			/** @type {boolean} */ rowAlive = false,
			/** @type {boolean} */ colAlive = false,
			/** @type {boolean} */ liveRowAlive = false,
			/** @type {boolean} */ liveColAlive = false,
			/** @type {number} */ im1 = 0,
			/** @type {number} */ im2 = 0,
			/** @type {number} */ iprm1 = 0,
			/** @type {number} */ imrm1 = 0,
			/** @type {number} */ imrm2 = 0,
			/** @type {number} */ ipminrow = 0,
			/** @type {number} */ ipr = 0,
			/** @type {number} */ jpr = 0,
			/** @type {number} */ jmr = 0,
			/** @type {number} */ jpmincol = 0,
			/** @type {boolean} */ useRandom = this.useRandom,
			/** @type {Random} */ myRand = this.myRand,
			/** @type {Float32Array} */ birthChances = this.birthChances,
			/** @type {Float32Array} */ survivalChances = this.survivalChances,
			/** @type {Float32Array} */ immunityChances = this.immunityChances,

			// maximum generations state
			/** @const {number} */ maxGenState = this.engine.multiNumStates + this.engine.historyStates - 1,

			// maximum dead state number
			/** @const {number} */ deadState = this.engine.historyStates,

			// minimum dead state number
			/** @const {number} */ minDeadState = (this.engine.historyStates > 0 ? 1 : 0),
			/** @type {Int32Array} */ countRowIm1 = null,
			/** @type {Int32Array} */ countRowIm2 = null,
			/** @type {Int32Array} */ countRowIpr = null,
			/** @type {Int32Array} */ countRowIprm1 = null,
			/** @type {Int32Array} */ countRowImrm1 = null,
			/** @type {Int32Array} */ countRowImrm2 = null;

		// check for bounded grid
		if (this.engine.boundedGridType !== -1) {
			// get grid extent
			gridLeftX = Math.round((this.engine.width - bgWidth) / 2);
			gridBottomY = Math.round((this.engine.height - bgHeight) / 2);
			gridRightX = gridLeftX + bgWidth - 1;
			gridTopY = gridBottomY + bgHeight - 1;

			// if B0 then process every cell
			if (birthList[0] === 255) {
				leftX = gridLeftX + xrange;
				rightX = gridRightX - xrange;
				topY = gridTopY - yrange;
				bottomY = gridBottomY + yrange;
			}

			// check if the bounded grid is a torus
			if (this.engine.boundedGridType === 1) {
				// extend range if needed for wrap
				if (leftX - gridLeftX < xrange) {
					rightX = gridRightX;
				}
				if (gridRightX - rightX < xrange) {
					leftX = gridLeftX;
				}
				if (gridTopY - topY < yrange) {
					bottomY = gridBottomY;
				}
				if (bottomY - gridBottomY < yrange) {
					topY = gridTopY;
				}
				this.wrapTorusHROT(gridLeftX, gridBottomY, gridRightX, gridTopY);
			}

			// fit to bounded grid
			if (leftX - gridLeftX < xrange) {
				leftX = gridLeftX + xrange;
			}
			if (gridRightX - rightX < xrange) {
				rightX = gridRightX - xrange;
			}
			if (gridTopY - topY < yrange) {
				topY = gridTopY - yrange;
			}
			if (bottomY - gridBottomY < yrange) {
				bottomY = gridBottomY + yrange;
			}

			if (type === this.manager.mooreHROT) {
				leftX -= rx2;
				bottomY -= ry2;
				rightX += rx2;
				topY += ry2;
			} else {
				if (type === this.manager.vonNeumannHROT && xrange > this.rangeVN) {
					leftX -= xrange;
					bottomY -= yrange;
					rightX += xrange;
					topY += yrange;
				}
			}
		}

		// compute counts for given neighborhood
		if (type === this.manager.mooreHROT) {
			// temporarily expand bounding box
			leftX -= rx2;
			bottomY -= ry2;
			rightX += rx2;
			topY += ry2;

			// put zeros in top 2*range rows
			for (y = bottomY; y < bottomY + ry2; y += 1) {
				counts[y].fill(0, leftX, rightX + 1);
			}

			// put zeros in left 2*range columns
			for (y = bottomY + ry2; y <= topY; y += 1) {
				counts[y].fill(0, leftX, leftX + rx2);
			}


			// calculate cumulative counts for each column
			var timing = performance.now();

			if (Controller.useWASM) {
				WASM.cumulativeMooreCountsN(
					counts.whole.byteOffset |0,
					colourGrid.whole.byteOffset |0,
					(bottomY + ry2) | 0,
					(leftX + rx2) | 0,
					topY | 0,
					rightX | 0,
					maxGenState | 0,
					counts[0].length | 0,
					colourGrid[0].length | 0
				);
			} else {
				// calculate cumulative counts for each column
				for (y = bottomY + ry2; y <= topY; y += 1) {
					prevCountRow = counts[y - 1];
					countRow = counts[y];
					colourRow = colourGrid[y];
					count = 0;
					for (x = leftX + rx2; x <= rightX; x += 1) {
						if (colourRow[x] === maxGenState) {
							count += 1;
						}
						countRow[x] = prevCountRow[x] + count;
					}
				}
			}

			if (Controller.wasmTiming) {
				timing = performance.now() - timing;
				this.engine.view.menuManager.updateTimingItem("cumulativeCounts", timing, Controller.useWASM && Controller.wasmEnableHROTCounts && this.engine.view.wasmEnabled);
			}

			// restore limits
			leftX += xrange;
			bottomY += yrange;
			rightX -= xrange;
			topY -= yrange;

			if (this.engine.boundedGridType !== -1) {
				leftX += rx2;
				bottomY += ry2;
				rightX -= rx2;
				topY -= ry2;
			}

			// calculate final neighborhood counts and update cells

			// process bottom left cell
			state = colourGrid[bottomY][leftX];
			count = counts[bottomY + yrange][leftX + xrange];
			if (state <= deadState) {
				// this cell is dead
				if (birthList[count] === 255) {
					if (useRandom) {
						if (myRand.random() >= birthChances[count]) {
							// new cell is born
							state = maxGenState;
							births += 1;
						} else {
							if (state > minDeadState) {
								state -= 1;
							}
						}
					} else {
						// new cell is born
						state = maxGenState;
						births += 1;
					}
				} else {
					if (state > minDeadState) {
						state -= 1;
					}
				}
			} else if (state === maxGenState) {
				// this cell is alive
				if (survivalList[count] === 0) {
					if (useRandom) {
						// check for immunity
						if (myRand.random() >= immunityChances[count]) {
							// this cell survives
						} else {
							// cell decays by one state
							state -= 1;
							deaths += 1;
						}
					} else {
						// cell decays by one state
						state -= 1;
						deaths += 1;
					}
				} else {
					if (useRandom) {
						if (myRand.random() >= survivalChances[count]) {
							// this cell survives
						} else {
							// cell decays by one state
							state -= 1;
							deaths += 1;
						}
					}
				}
			} else {
				// this cell will eventually die
				if (state > minDeadState) {
					state -= 1;
				}
			}

			// update the cell
			colourGrid[bottomY][leftX] = state;
			if (state > minDeadState) {
				minX = leftX;
				maxX = leftX;
				minY = bottomY;
				maxY = bottomY;
				colourTileHistoryGrid[bottomY >> 4][leftX >> 8] |= (1 << (~(leftX >> 4) & 15));
				if (state === maxGenState) {
					population += 1;
				}
				if (state > deadState) {
					minX1 = leftX;
					maxX1 = leftX;
					minY1 = bottomY;
					maxY1 = bottomY;
				}
			}

			// process remainder of bottom row (bottom left cell was done above)
			rowAlive = false;
			liveRowAlive = false;
			countRow = counts[bottomY + yrange];
			prevCountRow = counts[bottomY + yrange];
			colourRow = colourGrid[bottomY];
			colourTileRow = colourTileHistoryGrid[bottomY >> 4];

			// check for non-deterministic algo
			if (useRandom) {
				// non-deterministic version
				for (x = leftX + 1; x <= rightX; x += 1) {
					state = colourRow[x];
					count = countRow[x + xrange] - prevCountRow[x - rxp1];
					if (state <= deadState) {
						// this cell is dead
						if (birthList[count] === 255) {
							if (myRand.random() >= birthChances[count]) {
								// new cell is born
								state = maxGenState;
								births += 1;
							} else {
								if (state > minDeadState) {
									state -= 1;
								}
							}
						} else {
							if (state > minDeadState) {
								state -= 1;
							}
						}
					} else if (state === maxGenState) {
						// this cell is alive
						if (survivalList[count] === 0) {
							if (myRand.random() >= immunityChances[count]) {
								// cell survivces
							} else {
								// cell decays by one state
								state -= 1;
								deaths += 1;
							}
						} else {
							if (myRand.random() >= survivalChances[count]) {
								// cell survives
							} else {
								// cell decays by one state
								state -= 1;
								deaths += 1;
							}
						}
					} else {
						// this cell will eventually die
						if (state > minDeadState) {
							state -= 1;
						}
					}

					// update the cell
					colourRow[x] = state;
					if (state > minDeadState) {
						if (x < minX) {
							minX = x;
						}
						if (x > maxX) {
							maxX = x;
						}
						rowAlive = true;
						colourTileRow[x >> 8] |= (1 << (~(x >> 4) & 15));
						if (state === maxGenState) {
							population += 1;
						}
						if (state > deadState) {
							if (x < minX1) {
								minX1 = x;
							}
							if (x > maxX1) {
								maxX1 = x;
							}
							liveRowAlive = true;
						}
					}
				}
			} else {
				// deterministic version
				for (x = leftX + 1; x <= rightX; x += 1) {
					state = colourRow[x];
					count = countRow[x + xrange] - prevCountRow[x - rxp1];
					if (state <= deadState) {
						// this cell is dead
						if (birthList[count] === 255) {
							// new cell is born
							state = maxGenState;
							births += 1;
						} else {
							if (state > minDeadState) {
								state -= 1;
							}
						}
					} else if (state === maxGenState) {
						// this cell is alive
						if (survivalList[count] === 0) {
							// cell decays by one state
							state -= 1;
							deaths += 1;
						}
					} else {
						// this cell will eventually die
						if (state > minDeadState) {
							state -= 1;
						}
					}

					// update the cell
					colourRow[x] = state;
					if (state > minDeadState) {
						if (x < minX) {
							minX = x;
						}
						if (x > maxX) {
							maxX = x;
						}
						rowAlive = true;
						colourTileRow[x >> 8] |= (1 << (~(x >> 4) & 15));
						if (state === maxGenState) {
							population += 1;
						}
						if (state > deadState) {
							if (x < minX1) {
								minX1 = x;
							}
							if (x > maxX1) {
								maxX1 = x;
							}
							liveRowAlive = true;
						}
					}
				}
			}

			if (rowAlive) {
				minY = bottomY;
				maxY = bottomY;
			}
			if (liveRowAlive) {
				minY1 = bottomY;
				maxY1 = bottomY;
			}

			// process remainder of left column (bottom left cell was done above)
			colAlive = false;
			liveColAlive = false;
			xpr = leftX + xrange;

			// check for non-deterministic algo
			if (useRandom) {
				// non-determinsitic version
				for (y = bottomY + 1; y <= topY; y += 1) {
					state = colourGrid[y][leftX];
					count = counts[y + yrange][xpr] - counts[y - ryp1][xpr];
					if (state <= deadState) {
						// this cell is dead
						if (birthList[count] === 255) {
							if (myRand.random() >= birthChances[count]) {
								// new cell is born
								state = maxGenState;
								births += 1;
							} else {
								if (state > minDeadState) {
									state -= 1;
								}
							}
						} else {
							if (state > minDeadState) {
								state -= 1;
							}
						}
					} else if (state === maxGenState) {
						// this cell is alive
						if (survivalList[count] === 0) {
							if (myRand.random() >= immunityChances[count]) {
								// cell survives
							} else {
								// cell decays by one state
								state -= 1;
								deaths += 1;
							}
						} else {
							if (myRand.random() >= survivalChances[count]) {
								// cell survives
							} else {
								// cell decays by one state
								state -= 1;
								deaths += 1;
							}
						}
					} else {
						// this cell will eventually die
						if (state > minDeadState) {
							state -= 1;
						}
					}

					// update the cell
					colourGrid[y][leftX] = state;
					if (state > minDeadState) {
						if (y < minY) {
							minY = y;
						}
						if (y > maxY) {
							maxY = y;
						}
						colAlive = true;
						colourTileHistoryGrid[y >> 4][leftX >> 8] |= (1 << (~(leftX >> 4) & 15));
						if (state === maxGenState) {
							population += 1;
						}
						if (state > deadState) {
							if (y < minY1) {
								minY1 = y;
							}
							if (y > maxY1) {
								maxY1 = y;
							}
							liveColAlive = true;
						}
					}
				}
			} else {
				// deterministic version
				for (y = bottomY + 1; y <= topY; y += 1) {
					state = colourGrid[y][leftX];
					count = counts[y + yrange][xpr] - counts[y - ryp1][xpr];
					if (state <= deadState) {
						// this cell is dead
						if (birthList[count] === 255) {
							// new cell is born
							state = maxGenState;
							births += 1;
						} else {
							if (state > minDeadState) {
								state -= 1;
							}
						}
					} else if (state === maxGenState) {
						// this cell is alive
						if (survivalList[count] === 0) {
							// cell decays by one state
							state -= 1;
							deaths += 1;
						}
					} else {
						// this cell will eventually die
						if (state > minDeadState) {
							state -= 1;
						}
					}

					// update the cell
					colourGrid[y][leftX] = state;
					if (state > minDeadState) {
						if (y < minY) {
							minY = y;
						}
						if (y > maxY) {
							maxY = y;
						}
						colAlive = true;
						colourTileHistoryGrid[y >> 4][leftX >> 8] |= (1 << (~(leftX >> 4) & 15));
						if (state === maxGenState) {
							population += 1;
						}
						if (state > deadState) {
							if (y < minY1) {
								minY1 = y;
							}
							if (y > maxY1) {
								maxY1 = y;
							}
							liveColAlive = true;
						}
					}
				}
			}

			if (colAlive) {
				if (leftX < minX) {
					minX = leftX;
				}
				if (leftX > maxX) {
					maxX = leftX;
				}
			}
			if (liveColAlive) {
				if (leftX < minX1) {
					minX1 = leftX;
				}
				if (leftX > maxX1) {
					maxX1 = leftX;
				}
			}

			timing = performance.now();

			// compute the rest of the grid
			if (Controller.useWASM && Controller.wasmEnableNextGenerationHROTMoore && this.engine.view.wasmEnabled && !useRandom) {
				WASM.nextGenerationHROTMooreN(
					colourGrid.whole.byteOffset | 0, colourGrid[0].length | 0,
					colourTileHistoryGrid.whole.byteOffset | 0, colourTileHistoryGrid[0].length | 0,
					counts.whole.byteOffset | 0, counts[0].length | 0,
					useAlternate ? (this.altComboList.byteOffset | 0) : (this.comboList.byteOffset | 0),
					bottomY | 0, leftX | 0, topY | 0, rightX | 0,
					xrange | 0, yrange | 0,
					deadState | 0, minDeadState | 0, maxGenState | 0,
					this.sharedBuffer.byteOffset | 0,
					minX | 0, maxX | 0, minY | 0, maxY | 0,
					minX1 | 0, maxX1 | 0, minY1 | 0, maxY1 | 0,
					population | 0, births | 0, deaths | 0
				);

				minX = this.sharedBuffer[0];
				maxX = this.sharedBuffer[1];
				minY = this.sharedBuffer[2];
				maxY = this.sharedBuffer[3];
				minX1 = this.sharedBuffer[4];
				maxX1 = this.sharedBuffer[5];
				minY1 = this.sharedBuffer[6];
				maxY1 = this.sharedBuffer[7];
				population = this.sharedBuffer[8];
				births = this.sharedBuffer[9];
				deaths = this.sharedBuffer[10];
			} else {
				this.resetRowStats();
				this.createRowLookups(maxGenState, deadState, minDeadState);
				for (y = bottomY + 1; y <= topY; y += 1) {
					colourRow = colourGrid[y];
					colourTileRow = colourTileHistoryGrid[y >> 4];
					countRowYpr = counts[y + yrange];
					countRowYmrp1 = counts[y - ryp1];
					rowAlive = false;
					liveRowAlive = false;
					xpr = leftX + 1 + xrange;
					xmrp1 = leftX + 1 - rxp1;

					// check for non-deterministic algo
					if (useRandom) {
						// non-deterministic version
						for (x = leftX + 1; x <= rightX; x += 1) {
							state = colourRow[x];
							count = countRowYpr[xpr] +
								countRowYmrp1[xmrp1] -
								countRowYpr[xmrp1] -
								countRowYmrp1[xpr];
							if (state <= deadState) {
								// this cell is dead
								if (birthList[count] === 255) {
									if (myRand.random() >= birthChances[count]) {
										// new cell is born
										state = maxGenState;
										births += 1;
									} else {
										if (state > minDeadState) {
											state -= 1;
										}
									}
								} else {
									if (state > minDeadState) {
										state -= 1;
									}
								}
							} else if (state === maxGenState) {
								// this cell is alive
								if (survivalList[count] === 0) {
									if (myRand.random() >= immunityChances[count]) {
										// cell survives
									} else {
										// cell decays by one state
										state -= 1;
										deaths += 1;
									}
								} else {
									if (myRand.random() >= survivalChances[count]) {
										// cell survives
									} else {
										// cell decays by one state
										state -= 1;
										deaths += 1;
									}
								}
							} else {
								// this cell will eventually die
								if (state > minDeadState) {
									state -= 1;
								}
							}

							// update the cell
							colourRow[x] = state;
							if (state > minDeadState) {
								colourTileRow[x >> 8] |= (1 << (~(x >> 4) & 15));
								if (x < minX) {
									minX = x;
								}
								if (x > maxX) {
									maxX = x;
								}
								rowAlive = true;
								if (state === maxGenState) {
									population += 1;
								}
								if (state > deadState) {
									liveRowAlive = true;
									if (x < minX1) {
										minX1 = x;
									}
									if (x > maxX1) {
										maxX1 = x;
									}
								}
							}
							xpr += 1;
							xmrp1 += 1;
						}
					} else {
						// deterministic version
						for (x = leftX + 1; x <= rightX; x += 1) {
							rowCounts[x] = countRowYpr[x + xrange] +
								countRowYmrp1[x - rxp1] -
								countRowYpr[x - rxp1] -
								countRowYmrp1[x + xrange];
						}
						this.updateRowN(y, rowCounts, 0, leftX + 1, rightX, comboList, deadState, minDeadState);
					}

					if (rowAlive) {
						if (y < minY) {
							minY = y;
						}
						if (y > maxY) {
							maxY = y;
						}
					}
					if (liveRowAlive) {
						if (y < minY1) {
							minY1 = y;
						}
						if (y > maxY1) {
							maxY1 = y;
						}
					}
				}

				if (!useRandom) {
					// add the statistics from updating rows of cells
					population += this.rowPopulation;
					births += this.rowBirths;
					deaths += this.rowDeaths;
					minX = Math.min(minX, this.rowMinX);
					maxX = Math.max(maxX, this.rowMaxX);
					minY = Math.min(minY, this.rowMinY);
					maxY = Math.max(maxY, this.rowMaxY);
					minX1 = Math.min(minX1, this.rowMinX1);
					maxX1 = Math.max(maxX1, this.rowMaxX1);
					minY1 = Math.min(minY1, this.rowMinY1);
					maxY1 = Math.max(maxY1, this.rowMaxY1);
				}
			}

			if (Controller.wasmTiming) {
				timing = performance.now() - timing;
				this.engine.view.menuManager.updateTimingItem("nextHROTMoore", timing, Controller.useWASM && Controller.wasmEnableNextGenerationHROTMoore && this.engine.view.wasmEnabled);
			}

			// save statistics
			this.engine.population = population;
			this.engine.births = births;
			this.engine.deaths = deaths;

			// don't update bounding box if zero population
			if (population > 0) {
				this.engine.zoomBox.leftX = minX;
				this.engine.zoomBox.rightX = maxX;
				this.engine.zoomBox.bottomY = minY;
				this.engine.zoomBox.topY = maxY;
				this.engine.HROTBox.leftX = minX1;
				this.engine.HROTBox.rightX = maxX1;
				this.engine.HROTBox.bottomY = minY1;
				this.engine.HROTBox.topY = maxY1;
			}
		} else {
			if (type === this.manager.vonNeumannHROT && xrange > this.rangeVN) {
				// set variables to use in getCount
				leftX -= xrange;
				rightX += xrange;
				bottomY -= yrange;
				topY += yrange;
				if (this.engine.boundedGridType === -1) {
					leftX -= xrange;
					rightX += xrange;
					bottomY -= yrange;
					topY += yrange;
				}
				this.nrows = topY - bottomY + 1;
				this.ncols = rightX - leftX + 1;
				this.ccht = (this.nrows + (this.ncols - 1) / 2) | 0;
				this.halfccwd = (this.ncols / 2) | 0;

				var timing = performance.now();

				// calculate cumulative counts in top left corner of colcounts
				if (Controller.useWASM && Controller.wasmEnableHROTCounts && this.engine.view.wasmEnabled) {
					WASM.cumulativeVNCountsN(
						this.engine.height | 0,
						this.ccht | 0,
						this.ncols | 0,
						this.nrows | 0,
						bottomY | 0,
						leftX | 0,
						maxGenState | 0,
						this.halfccwd | 0,
						counts.whole.byteOffset | 0,
						colourGrid.whole.byteOffset | 0,
						counts[0].length | 0,
						colourGrid[0].length | 0
					);
				} else {
					for (i = 0; i < this.ccht; i += 1) {
						if (i + bottomY < this.engine.height) {
							countRow = counts[i];
							colourRow = colourGrid[i + bottomY];
							im1 = i - 1;
							im2 = im1 - 1;
							countRowIm1 = counts[im1];
							countRowIm2 = counts[im2];
							for (j = 0; j <= this.ncols; j += 1) {
								countRow[j] = this.getCount2(im1, j - 1, countRowIm1) + this.getCount2(im1, j + 1, countRowIm1) - this.getCount2(im2, j, countRowIm2);
								if (i < this.nrows) {
									if (colourRow[j + leftX] === maxGenState) {
										countRow[j] += 1;
									}
								}
							}
						}
					}
				}

				if (Controller.wasmTiming) {
					timing = performance.now() - timing;
					this.engine.view.menuManager.updateTimingItem("cumulativeCounts", timing, Controller.useWASM && Controller.wasmEnableHROTCounts && this.engine.view.wasmEnabled);
				}

				timing = performance.now();

				// calculate final neighborhood counts and update the corresponding cells in the grid
				if (Controller.useWASM && Controller.wasmEnableNextGenerationHROTVN && this.engine.view.wasmEnabled && !useRandom) {
					WASM.nextGenerationHROTVNN(
						colourGrid.whole.byteOffset | 0, colourGrid[0].length | 0,
						colourTileHistoryGrid.whole.byteOffset | 0, colourTileHistoryGrid[0].length | 0,
						counts.whole.byteOffset | 0, counts[0].length | 0,
						useAlternate ? (this.altComboList.byteOffset | 0) : (this.comboList.byteOffset | 0),
						bottomY | 0, leftX | 0,
						xrange | 0, yrange | 0,
						this.nrows | 0, this.ncols | 0,
						deadState | 0, minDeadState | 0, maxGenState | 0,
						this.ccht | 0, this.halfccwd | 0,
						this.sharedBuffer.byteOffset | 0,
						minX | 0, maxX | 0, minY | 0, maxY | 0,
						minX1 | 0, maxX1 | 0, minY1 | 0, maxY1 | 0,
						population | 0, births | 0, deaths | 0
					);

					minX = this.sharedBuffer[0];
					maxX = this.sharedBuffer[1];
					minY = this.sharedBuffer[2];
					maxY = this.sharedBuffer[3];
					minX1 = this.sharedBuffer[4];
					maxX1 = this.sharedBuffer[5];
					minY1 = this.sharedBuffer[6];
					maxY1 = this.sharedBuffer[7];
					population = this.sharedBuffer[8];
					births = this.sharedBuffer[9];
					deaths = this.sharedBuffer[10];
				} else {
					this.resetRowStats();
					this.createRowLookups(maxGenState, deadState, minDeadState);
					for (i = yrange; i < this.nrows - yrange; i += 1) {
						im1 = i - 1;
						countRowIm1 = counts[im1];
						ipr = i + yrange;
						countRowIpr = counts[ipr];
						iprm1 = ipr - 1;
						countRowIprm1 = counts[iprm1];
						imrm1 = i - yrange - 1;
						countRowImrm1 = counts[imrm1];
						imrm2 = imrm1 - 1;
						countRowImrm2 = counts[imrm2];
						ipminrow = i + bottomY;
						colourRow = colourGrid[ipminrow];
						colourTileRow = colourTileHistoryGrid[ipminrow >> 4];
						rowAlive = false;
						liveRowAlive = false;

						// check for non-deterministic algo
						if (useRandom) {
							// non-deterministic version
							for (j = xrange; j < this.ncols - xrange; j += 1) {
								jpr = j + xrange;
								jmr = j - xrange;
								count = this.getCount2(ipr , j, countRowIpr)   - this.getCount2(im1 , jpr + 1, countRowIm1) - this.getCount2(im1 , jmr - 1, countRowIm1) + this.getCount2(imrm2 , j, countRowImrm2) +
										this.getCount2(iprm1 , j, countRowIprm1) - this.getCount2(im1 , jpr, countRowIm1)     - this.getCount2(im1 , jmr, countRowIm1)     + this.getCount2(imrm1 , j, countRowImrm1);
								jpmincol = j + leftX;
								state = colourRow[jpmincol];
								if (state <= deadState) {
									if (birthList[count] === 255) {
										if (myRand.random() >= birthChances[count]) {
											// new cell is born
											state = maxGenState;
											births += 1;
										} else {
											if (state > minDeadState) {
												state -= 1;
											}
										}
									} else {
										if (state > minDeadState) {
											state -= 1;
										}
									}
								} else if (state === maxGenState) {
									// this cell is alive
									if (survivalList[count] === 0) {
										if (myRand.random() >= immunityChances[count]) {
											// cell survives
										} else {
											// cell decays by one state
											state -= 1;
											deaths += 1;
										}
									} else {
										if (myRand.random() >= survivalChances[count]) {
											// cell survives
										} else {
											// cell decays by one state
											state -= 1;
											deaths += 1;
										}
									}
								} else {
									// this cell will eventually die
									if (state > minDeadState) {
										state -= 1;
									}
								}

								// update the cell
								colourRow[jpmincol] = state;
								if (state > minDeadState) {
									colourTileRow[jpmincol >> 8] |= (1 << (~(jpmincol >> 4) & 15));
									if (jpmincol < minX) {
										minX = jpmincol;
									}
									if (jpmincol > maxX) {
										maxX = jpmincol;
									}
									rowAlive = true;
									if (state === maxGenState) {
										population += 1;
									}
									if (state > deadState) {
										liveRowAlive = true;
										if (jpmincol < minX1) {
											minX1 = jpmincol;
										}
										if (jpmincol > maxX1) {
											maxX1 = jpmincol;
										}
									}
								}
							}
						} else {
							// deterministic version
							for (j = xrange; j < this.ncols - xrange; j += 1) {
								jpr = j + xrange;
								jmr = j - xrange;
								rowCounts[j] = this.getCount2(ipr , j, countRowIpr)   - this.getCount2(im1 , jpr + 1, countRowIm1) - this.getCount2(im1 , jmr - 1, countRowIm1) + this.getCount2(imrm2 , j, countRowImrm2) +
										this.getCount2(iprm1 , j, countRowIprm1) - this.getCount2(im1 , jpr, countRowIm1)     - this.getCount2(im1 , jmr, countRowIm1)     + this.getCount2(imrm1 , j, countRowImrm1);
							}
							this.updateRowN(ipminrow, rowCounts, -leftX, xrange + leftX, this.ncols - xrange - 1 + leftX, comboList, deadState, minDeadState);
						}

						if (rowAlive) {
							if (ipminrow < minY) {
								minY = ipminrow;
							}
							if (ipminrow > maxY) {
								maxY = ipminrow;
							}
						}
						if (liveRowAlive) {
							if (ipminrow < minY1) {
								minY1 = ipminrow;
							}
							if (ipminrow > maxY1) {
								maxY1 = ipminrow;
							}
						}
					}

					if (!useRandom) {
						// add the statistics from updating rows of cells
						population += this.rowPopulation;
						births += this.rowBirths;
						deaths += this.rowDeaths;
						minX = Math.min(minX, this.rowMinX);
						maxX = Math.max(maxX, this.rowMaxX);
						minY = Math.min(minY, this.rowMinY);
						maxY = Math.max(maxY, this.rowMaxY);
						minX1 = Math.min(minX1, this.rowMinX1);
						maxX1 = Math.max(maxX1, this.rowMaxX1);
						minY1 = Math.min(minY1, this.rowMinY1);
						maxY1 = Math.max(maxY1, this.rowMaxY1);
					}
				}

				if (Controller.wasmTiming) {
					timing = performance.now() - timing;
					this.engine.view.menuManager.updateTimingItem("nextHROTvN", timing, Controller.useWASM && Controller.wasmEnableNextGenerationHROTVN && this.engine.view.wasmEnabled);
				}

				// save statistics
				this.engine.population = population;
				this.engine.births = births;
				this.engine.deaths = deaths;

				// don't update bounding box if zero population
				if (population > 0) {
					this.engine.zoomBox.leftX = minX;
					this.engine.zoomBox.rightX = maxX;
					this.engine.zoomBox.bottomY = minY;
					this.engine.zoomBox.topY = maxY;
					this.engine.HROTBox.leftX = minX1;
					this.engine.HROTBox.rightX = maxX1;
					this.engine.HROTBox.bottomY = minY1;
					this.engine.HROTBox.topY = maxY1;
				}
			} else {
				// determine neighbourhood type
				switch (type) {
					case this.manager.cornerEdgeHROT:
						// corner/edge
						this.nextGenerationCornerEdgeN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.asteriskHROT:
						// asterisk
						this.nextGenerationAsteriskN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.tripodHROT:
						// tripod
						this.nextGenerationTripodN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.weightedHROT:
						// weighted
						this.nextGenerationWeightedN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.customHROT:
						// custom
						this.nextGenerationCustomN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.hashHROT:
						// hash
						this.nextGenerationHashN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.checkerHROT:
						// checkerboard
						this.nextGenerationCheckerboardN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.alignedCheckerHROT:
						// checkerboard
						this.nextGenerationAlignedCheckerboardN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.hexHROT:
						// hexagonal
						this.nextGenerationHexagonalN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.saltireHROT:
						// saltire
						this.nextGenerationSaltireN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.starHROT:
						// star
						this.nextGenerationStarN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.crossHROT:
						// cross
						this.nextGenerationCrossN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.triangularHROT:
						// triangular
						this.nextGenerationTriangularN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.gaussianHROT:
						// gaussian
						this.nextGenerationGaussianN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					case this.manager.vonNeumannHROT:
						// short range von Neumann
						this.nextGenerationVNN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;

					default:
						// L2 or circular
						this.nextGenerationShapedN(leftX, bottomY, rightX, topY, xrange, yrange);
						break;
				}

			}
		}

		// adjust range if using bounded grid
		if (this.engine.boundedGridType !== -1) {
			if (leftX < gridLeftX + xrange) {
				leftX = gridLeftX + xrange;
			}
			if (rightX > gridRightX - xrange) {
				rightX = gridRightX - xrange;
			}
			if (bottomY < gridBottomY + yrange) {
				bottomY = gridBottomY + yrange;
			}
			if (topY > gridTopY - yrange) {
				topY = gridTopY - yrange;
			}
		}

		// compute next generation from counts if not Moore which was done above
		if (type !== this.manager.mooreHROT && !(type === this.manager.vonNeumannHROT && xrange > this.rangeVN)) {
			this.updateGridFromCountsHROT(leftX, bottomY, rightX, topY, useAlternate);
		}

		// check if there is a Torus bounded grid
		if (this.engine.boundedGridType === 1) {
			// clear outside
			this.clearHROTOutside(gridLeftX, gridBottomY, gridRightX, gridTopY);
		}
	};

	// update the life grid using HROT
	HROT.prototype.nextGenerationHROT = function(/** @type {number} */ counter) {
		// whether to use the alternate rule
		var	/** @type {boolean} */ useAlternate = false;

		// use alternate rule if specified and odd generation
		if (this.altSpecified && ((counter & 1) === 1)) {
			useAlternate = true;
		}

		// WASM version is faster than short range VN algo
		if (Controller.useWASM && this.engine.view.wasmEnabled) {
			this.rangeVN = 0;
		} else {
			this.rangeVN = 10;
		}

		if (this.scount === 2) {
			// use 2 state version
			this.nextGenerationHROT2(useAlternate);
		} else {
			// use >2 state version
			this.nextGenerationHROTN(useAlternate);
		}
	};
