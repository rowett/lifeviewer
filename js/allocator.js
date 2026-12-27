// Allocator
// Handles typed memory allocation for 1D and 2D arrays.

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

	// allocation bits
	var AllocBits = {
		// - - c f s w w w
		// c = 1 clamped, 0 not
		// f = 1 float, 0 int
		// s = 1 unsigned, 0 signed
		// w w w = 2^type width in bytes
		/** @const {number} */ clampedMask : 1 << 5,
		/** @const {number} */ floatMask : 1 << 4,
		/** @const {number} */ unsignedMask : 1 << 3,
		/** @const {number} */ sizeMask : (1 << 0) | (1 << 1) | (1 << 2),
		/** @const {number} */ size1 : 0,	// 1 byte, 8 bits
		/** @const {number} */ size2 : 1,	// 2 bytes, 16 bits
		/** @const {number} */ size4 : 2,	// 4 bytes, 32 bits
		/** @const {number} */ size8 : 3	// 8 bytes, 64 bits
	};

	// allocation type
	var Type = {
		// types
		/** @const {number} */ Uint8 : AllocBits.unsignedMask | AllocBits.size1,
		/** @const {number} */ Uint8Clamped : AllocBits.clampedMask | AllocBits.unsignedMask | AllocBits.size1,
		/** @const {number} */ Uint16 : AllocBits.unsignedMask | AllocBits.size2,
		/** @const {number} */ Uint32 : AllocBits.unsignedMask | AllocBits.size4,
		/** @const {number} */ Int8 : AllocBits.size1,
		/** @const {number} */ Int16 : AllocBits.size2,
		/** @const {number} */ Int32 : AllocBits.size4,
		/** @const {number} */ Float32 : AllocBits.floatMask | AllocBits.size4,
		/** @const {number} */ Float64 : AllocBits.floatMask | AllocBits.size8
	};

	// size in bytes for the given type
	/** @type function(number) : number */
	Type.sizeInBytes = function(type) {
		return (1 << (type & AllocBits.sizeMask));
	};

	// name as string for the given type
	/** @type function(number) : string */
	Type.typeName = function(type) {
		var	/** @type {string} */ typeName = "";

		// check type
		if ((type & AllocBits.floatMask) !== 0) {
			typeName = "Float";
		} else {
			// check sign
			if ((type & AllocBits.unsignedMask) !== 0) {
				typeName = "Uint";
			} else {
				typeName = "Int";
			}
		}

		// check size
		typeName += (1 << (type & AllocBits.sizeMask)) * 8;

		// check clamped
		if ((type & AllocBits.clampedMask) !== 0) {
			typeName += "Cl";
		}

		// return the name
		return typeName;
	};

	// allocation info
	/**
	 * @constructor
	 */
	function AllocationInfo(/** @type {number} */ type, /** @type {number} */ elements, /** @type {string} */ name, /** @type {number} */ offset) {
		// save information
		/** @type {number} */ this.dataType = type;
		/** @type {string} */ this.name = name;
		/** @type {number} */ this.elements = elements;
		/** @type {number} */ this.size = elements * Type.sizeInBytes(type);
		/** @type {number} */ this.number = 1;
		/** @type {number} */ this.offset = offset;
	}

	// allocator
	/**
	 * @constructor
	 */
	function Allocator() {
		// allocations
		/** @type {Array} */ this.allocations = [];

		// number of major allocations
		/** @type {number} */ this.numAllocs = 0;

		// number of bytes allocated
		/** @type {number} */ this.totalBytes = 0;

		// number of frees (technically overwrites)
		/** @type {number} */ this.numFrees = 0;

		// number of bytes freed
		/** @type {number} */ this.totalFreedBytes = 0;

		// wasm heap pointer
		/** @type {number} */ this.wasmPointer = 128;

		// wasm top of memory pointer
		/** @type {number} */ this.wasmMemTop = 0;

		// sizes of current wasm heap allocations (keyed by the array so an array from before a reset can't be released)
		/** @type {Map<Object,number>} */ this.wasmBlocks = new Map();

		// released parts of the wasm heap as [offset, size] in offset order
		/** @type {Array<Array<number>>} */ this.wasmFree = [];
	}

	// reset the allocator
	Allocator.prototype.reset = function(/** @type {number} */ pointer) {
		//console.log("Allocator reset to " + pointer);
		this.wasmPointer = pointer;
		this.allocations = [];
		this.numAllocs = 0;
		this.numFrees = 0;
		this.totalBytes = 0;
		this.totalFreedBytes = 0;
		this.wasmBlocks.clear();
		this.wasmFree = [];
	};

	// release an allocation so the memory can be reused (does nothing unless it is a current wasm heap allocation)
	Allocator.prototype.release = function(/** @type {Object} */ array) {
		var	/** @type {number|undefined} */ size = array ? this.wasmBlocks.get(array) : 0,
			/** @type {number} */ offset = 0,
			/** @type {Array<Array<number>>} */ free = this.wasmFree,
			/** @type {number} */ i = 0;

		if (size) {
			this.wasmBlocks.delete(array);
			offset = array.byteOffset;

			// find where the block goes
			while (i < free.length && free[i][0] < offset) {
				i += 1;
			}
			free.splice(i, 0, [offset, size]);

			// join with the next and previous blocks
			if (i + 1 < free.length && free[i][0] + free[i][1] === free[i + 1][0]) {
				free[i][1] += free[i + 1][1];
				free.splice(i + 1, 1);
			}
			if (i > 0 && free[i - 1][0] + free[i - 1][1] === free[i][0]) {
				free[i - 1][1] += free[i][1];
				free.splice(i, 1);
			}

			// give the last block back to the heap
			i = free.length - 1;
			if (free[i][0] + free[i][1] === this.wasmPointer) {
				this.wasmPointer = free[i][0];
				free.pop();
			}
		}
	};

	// release an array matrix
	Allocator.prototype.releaseMatrix = function(/** @type {Array} */ matrix) {
		if (matrix) {
			this.release(matrix.whole);
		}
	};

	// find released memory for an allocation, returns the offset or -1 if there is none
	/** @returns {number} */
	Allocator.prototype.reuse = function(/** @type {number} */ size) {
		var	/** @type {number} */ result = -1,
			/** @type {number} */ i = 0,
			/** @type {Array<number>} */ block = null;

		while (i < this.wasmFree.length && result === -1) {
			block = this.wasmFree[i];
			if (block[1] >= size) {
				result = block[0];
				block[0] += size;
				block[1] -= size;
				if (block[1] === 0) {
					this.wasmFree.splice(i, 1);
				}
			}
			i += 1;
		}

		return result;
	};

	// reset the top of memory pointer
	Allocator.prototype.resetTop = function() {
		this.wasmMemTop = WASM.memory.buffer.byteLength;
	};

	// output a specific allocation as a string
	/** @returns {string} */
	Allocator.prototype.allocationInfo = function(/** @type {number} */ which) {
		var	/** @type {string} */ result = "",
			/** @type {AllocationInfo} */ info = null;

		// check the allocation exists
		if (which >= 0 && which < this.allocations.length) {
			// get the allocation information
			info = this.allocations[which];

			// output info
			result = Type.typeName(info.dataType) + "\t" + info.elements + "\t" + info.name + "\t" + info.number;
		}

		// return the string
		return result;
	};

	// get size of existing allocation (or 0 if none)
	/** @returns {number} */
	Allocator.prototype.getInfoFor = function(/** @type {string} */ name) {
		var	/** @type {number} */ result = 0,
			/** @type {boolean} */ found = false,
			/** @type {number} */ i = 0,
			/** @type {AllocationInfo} */ allocation = null;

		while (i < this.allocations.length && !found) {
			allocation = this.allocations[i];
			if (name === allocation.name) {
				found = true;
				result = allocation.size;
			} else {
				i += 1;
			}
		}

		return result;
	};

	// save allocation information
	Allocator.prototype.saveAllocationInfo = function(/** @type {number} */ type, /** @type {number} */ elements, /** @type {string} */ name, /** @type {number} */ offset) {
		var	/** @type {number} */ i = 0,
			/** @type {boolean} */ found = false,
			/** @type {AllocationInfo} */ allocation = null;

		// check if there was already an allocation with this name
		while (i < this.allocations.length && !found) {
			// get the next allocation
			allocation = this.allocations[i];
			if (name === allocation.name) {
				// found allocation
				found = true;

				// update frees
				this.numFrees += 1;

				// update bytes freed
				this.totalFreedBytes += allocation.elements * Type.sizeInBytes(allocation.dataType);
			} else {
				i += 1;
			}
		}

		// check if the allocation was found
		if (found) {
			// update existing slot
			this.allocations[i].dataType = type;
			this.allocations[i].elements = elements;
			this.allocations[i].number += 1;
			this.allocations[i].size = elements * Type.sizeInBytes(type);
			this.allocations[i].offset = offset;
		} else {
			// create a new allocation record
			i = this.allocations.length;
			this.allocations[i] = new AllocationInfo(type, elements, name, offset);
		}

		// increment number of major allocations
		this.numAllocs += 1;

		// update total bytes allocated
		this.totalBytes += (elements * Type.sizeInBytes(type));
		//console.log(type, elements, name, heapPtr);
	};

	// get typed view of a memory buffer
	/** @returns {Uint8Array|Uint8ClampedArray|Uint16Array|Uint32Array|Int8Array|Int16Array|Int32Array|Float32Array|Float64Array|null} */
	Allocator.prototype.typedView = function(/** @type {Uint8Array|Uint8ClampedArray|Uint16Array|Uint32Array|Int8Array|Int16Array|Int32Array|Float32Array|Float64Array} */ whole,
			/** @type {number} */ type, /** @type {number} */ elements, /** @type {number} */ offset, /** @type {string} */ name) {
		var	/** @type {Uint8Array|Uint8ClampedArray|Uint16Array|Uint32Array|Int8Array|Int16Array|Int32Array|Float32Array|Float64Array|null} */ result = null,
			/** @type {ArrayBuffer} */ buffer = whole.buffer,
			/** @type {number} */ byteOffset = offset * Type.sizeInBytes(type) + whole.byteOffset;

		// get view of memory
		switch (type) {
		// unsigned 8bit integer
		case Type.Uint8:
			result = new Uint8Array(buffer, byteOffset, elements);
			break;

		// unsigned 8bit clamped integer
		case Type.Uint8Clamped:
			result = new Uint8Array(buffer, byteOffset, elements);
			break;

		// unsigned 16bit integer
		case Type.Uint16:
			result = new Uint16Array(buffer, byteOffset, elements);
			break;

		// unsigned 32bit integer
		case Type.Uint32:
			result = new Uint32Array(buffer, byteOffset, elements);
			break;

		// signed 8bit integer
		case Type.Int8:
			result = new Int8Array(buffer, byteOffset, elements);
			break;

		// signed 16bit integer
		case Type.Int16:
			result = new Int16Array(buffer, byteOffset, elements);
			break;

		// signed 32bit integer
		case Type.Int32:
			result = new Int32Array(buffer, byteOffset, elements);
			break;

		// signed 32bit float
		case Type.Float32:
			result = new Float32Array(buffer, byteOffset, elements);
			break;

		// signed 64bit float
		case Type.Float64:
			result = new Float64Array(buffer, byteOffset, elements);
			break;

		default:
			// illegal type specified
			result = null;
			alert("Illegal type specified to allocator.typedView for " + name + ": " + type);
		}

		// return memory
		return result;
	};

	// get typed memory block
	/** @returns {Uint8Array|Uint8ClampedArray|Uint16Array|Uint32Array|Int8Array|Int16Array|Int32Array|Float32Array|Float64Array|null} */
	Allocator.prototype.typedMemory = function(/** @type {number} */ type, /** @type {number} */ elements, /** @type {string} */ name, /** @type {boolean} */ wasmHeap, /** @type {boolean} */ atTop) {
		var	/** @type {Uint8Array|Uint8ClampedArray|Uint16Array|Uint32Array|Int8Array|Int16Array|Int32Array|Float32Array|Float64Array|null} */ result = null,
			/** @type {number} */ size = elements * Type.sizeInBytes(type),
			/** @type {number} */ blockSize = Math.ceil(size / 16) * 16,
			/** @type {number} */ where = (this.wasmPointer >>> 0),
			/** @type {number} */ reused = -1;

		// check if allocation at top of heap required
		if (atTop) {
			// allocate from top of memory 16 byte aligned
			where = ((this.wasmMemTop - size) & ~15) >>> 0;

			// update top of memory pointer
			this.wasmMemTop = where;
		} else if (wasmHeap && size > 0) {
			// use released memory if there is any big enough
			reused = this.reuse(blockSize);
			if (reused !== -1) {
				where = reused;
			}
		}

		// allocate memory
		try {
			// the allocations from the top and bottom of the heap must not overlap
			if (wasmHeap && reused === -1 && this.wasmMemTop > 0 && (atTop ? where < this.wasmPointer : where + blockSize > this.wasmMemTop)) {
				throw new RangeError("WebAssembly heap is full");
			}

			switch (type) {
			// unsigned 8bit integer
			case Type.Uint8:
				if (wasmHeap) {
					result = new Uint8Array(WASM.memory.buffer, where, elements);
				} else {
					result = new Uint8Array(elements);
				}
				break;

			// unsigned 8bit clamped integer
			case Type.Uint8Clamped:
				if (wasmHeap) {
					result = new Uint8ClampedArray(WASM.memory.buffer, where, elements);
				} else {
					result = new Uint8ClampedArray(elements);
				}
				break;

			// unsigned 16bit integer
			case Type.Uint16:
				if (wasmHeap) {
					result = new Uint16Array(WASM.memory.buffer, where, elements);
				} else {
					result = new Uint16Array(elements);
				}
				break;

			// unsigned 32bit integer
			case Type.Uint32:
				if (wasmHeap) {
					result = new Uint32Array(WASM.memory.buffer, where, elements);
				} else {
					result = new Uint32Array(elements);
				}
				break;

			// signed 8bit integer
			case Type.Int8:
				if (wasmHeap) {
					result = new Int8Array(WASM.memory.buffer, where, elements);
				} else {
					result = new Int8Array(elements);
				}
				break;

			// signed 16bit integer
			case Type.Int16:
				if (wasmHeap) {
					result = new Int16Array(WASM.memory.buffer, where, elements);
				} else {
					result = new Int16Array(elements);
				}
				break;

			// signed 32bit integer
			case Type.Int32:
				if (wasmHeap) {
					result = new Int32Array(WASM.memory.buffer, where, elements);
				} else {
					result = new Int32Array(elements);
				}
				break;

			// signed 32bit float
			case Type.Float32:
				if (wasmHeap) {
					result = new Float32Array(WASM.memory.buffer, where, elements);
				} else {
					result = new Float32Array(elements);
				}
				break;

			// signed 64bit float
			case Type.Float64:
				if (wasmHeap) {
					result = new Float64Array(WASM.memory.buffer, where, elements);
				} else {
					result = new Float64Array(elements);
				}
				break;

			default:
				// illegal type specified
				result = null;
				alert("Illegal type specified to allocator.typedMemory for " + name + ": " + type);
			}
		} catch(e) {
			alert(ViewConstants.externalViewerTitle + " is out of memory\n\nFailed to allocate " + elements + " element " + Type.typeName(type) + " array for " + name + "\n\n" + e);
		}

		// if the allocation succeeded for the WASM heap then update the heap pointer
		if (result !== null && wasmHeap && !atTop && size > 0) {
			if (reused === -1) {
				this.wasmPointer += blockSize;
			}
			this.wasmBlocks.set(result, blockSize);
		}

		// return memory
		return result;
	};

	// allocate typed memory
	/** @returns {Uint8Array|Uint8ClampedArray|Uint16Array|Uint32Array|Int8Array|Int16Array|Int32Array|Float32Array|Float64Array|null} */
	Allocator.prototype.allocate = function(/** @type {number} */ type, /** @type {number} */ elements, /** @type {string} */ name, /** @type {boolean} */ wasmHeap) {
		var	/** @type {Uint8Array|Uint8ClampedArray|Uint16Array|Uint32Array|Int8Array|Int16Array|Int32Array|Float32Array|Float64Array|null} */ result = null;

		//console.log("allocate(" + Type.typeName(type) + ", " + elements + ", " + name + (wasmHeap ? (", WASM " + String(this.wasmPointer) + ")") : ")"));

		// get typed block of memory
		result = this.typedMemory(type, elements, name, wasmHeap, false);

		// check if allocation succeeded
		if (result) {
			if (wasmHeap) {
				// clear the memory block
				result.fill(0);

				//console.log(name, elements + " x " + Type.typeName(type) + " @ " + result.byteOffset, " used: " + (result.byteOffset >> 20) + "Mb (" + ((100 * result.byteOffset) / WASM.memory.buffer.byteLength).toFixed(1) + "%)");
				name = "* " + name;
			}
				this.saveAllocationInfo(type, elements, name, result.byteOffset);
		}

		// return memory
		return result;
	};

	// allocate typed memory at top of heap
	/** @returns {Uint8Array|Uint8ClampedArray|Uint16Array|Uint32Array|Int8Array|Int16Array|Int32Array|Float32Array|Float64Array|null} */
	Allocator.prototype.allocateTop = function(/** @type {number} */ type, /** @type {number} */ elements, /** @type {string} */ name, /** @type {boolean} */ wasmHeap) {
		var	/** @type {Uint8Array|Uint8ClampedArray|Uint16Array|Uint32Array|Int8Array|Int16Array|Int32Array|Float32Array|Float64Array|null} */ result = null;

		// get typed block of memory
		result = this.typedMemory(type, elements, name, wasmHeap, true);

		// check if allocation succeeded
		if (result) {
			if (wasmHeap) {
				// clear the memory block
				result.fill(0);

				name = "^ " + name;
			}
			this.saveAllocationInfo(type, elements, name, result.byteOffset);
		}

		// return memory
		return result;
	};

	// return available heap in bytes
	/** @returns {number} */
	Allocator.prototype.availableHeap = function() {
		return this.wasmMemTop - this.wasmPointer;
	};

	// allocate typed memory when adding a row to a matrix
	/** @returns {Uint8Array|Uint8ClampedArray|Uint16Array|Uint32Array|Int8Array|Int16Array|Int32Array|Float32Array|Float64Array|null} */
	Allocator.prototype.allocateRow = function(/** @type {number} */ type, /** @type {number} */ elements, /** @type {string} */ name, /** @type {number} */ rows) {
		var	/** @type {Uint8Array|Uint8ClampedArray|Uint16Array|Uint32Array|Int8Array|Int16Array|Int32Array|Float32Array|Float64Array|null} */ result = null;

		// get typed block of memory
		if (elements > 0) {
			result = this.typedMemory(type, elements, name, false, false);
		}

		// check if allocation succeeded
		if (result || elements === 0) {
			this.saveAllocationInfo(type, elements * rows, name, result.byteOffset);
		}

		// return memory
		return result;
	};

	// get WASM heap pointer
	/** @returns {number} */
	Allocator.prototype.getHeapPointer = function() {
		return this.wasmPointer;
	};

	// set WASM heap pointer
	Allocator.prototype.setHeapPointer = function(/** @type {number} */ value) {
		this.wasmPointer = value;
	};

	// create an array matrix for a given type
	/** @returns {Array} */
	Array.matrix = function(/** @type {number} */ type, /** @type {number} */ m, /** @type {number} */ n, /** @type {number} */ initial, /** @type {Allocator} */ allocator, /** @type {string} */ name, /** @type {boolean} */ wasmHeap) {
		var	/** @type {number} */ i = 0,
			/** @type {Array} */ mat = [],
			/** @type {Uint8Array|Uint8ClampedArray|Uint16Array|Uint32Array|Int8Array|Int16Array|Int32Array|Float32Array|Float64Array|null} */ whole = null;

		// save reference the the type and allocator
		mat.allocator = allocator;
		mat.dataType = type;
		mat.whole = null;

		// create whole array
		whole = allocator.allocate(type, m * n, name, wasmHeap);

		// save reference to the whole array
		mat.whole = whole;

		// create rows if they are not empty and allocation succeeded
		if (whole) {
			if (n > 0) {
				while (i < m) {
					// create views of the rows
					mat[i] = allocator.typedView(whole, type, n, i * n, name);
					i += 1;
				}

				// check whether to fill with an initial value
				if (initial !== 0) {
					// fill the array with the initial value
					whole.fill(initial);
				}
			}
		}

		// return the matrix
		return mat;
	};

	// add an extra row to an array
	Array.addRow = function(/** @type {Array} */ source, /** @type {number} */ initial, /** @type {string} */ name) {
		// get the size of the source row
		var	/** @type {number} */ m = source[0].length,

			// create the new row
			/** @type {Uint8Array|Uint8ClampedArray|Uint16Array|Uint32Array|Int8Array|Int16Array|Int32Array|Float32Array|Float64Array|null} */ row = source.allocator.allocateRow(source.dataType, m, name, source.length + 1);

		// check whether to fill with an initial value
		if (initial !== 0) {
			// fill the array with initial value
			row.fill(initial);
		}

		// add to the array
		source[source.length] = row;
	};

	// copy source array matrix to destination matrix
	Array.copy = function(/** @type {Array} */ source, /** @type {Array} */ dest) {
		// copy buffer
		dest.whole.set(source.whole);
	};

	// create a typed view of the source matrix
	/** @returns {Array} */
	Array.matrixView = function(/** @type {number} */ type, /** @type {Array} */ source, /** @type {string} */ name) {
		var	/** @type {number} */ y = 0,
			/** @type {number} */ h = source.length,
			/** @type {Array} */ mat = [],
			/** @type {Allocator} */ allocator = source.allocator,
			/** @type {number} */ elements = source[0].length,
			/** @type {number} */ newElements = elements / Type.sizeInBytes(type);

		// iterate over the source array
		for (y = 0; y < h; y += 1) {
			// create a typed view of the source row
			mat[y] = allocator.typedView(source.whole, type, newElements, y * newElements, name);
		}
		mat.whole = allocator.typedView(source.whole, type, source.whole.length / Type.sizeInBytes(type), 0, "");

		// return typed view of matrix
		return mat;
	};
