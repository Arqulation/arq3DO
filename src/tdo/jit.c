/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The recompiler's machine-independent side, laid out like arqGBA's: blocks and how they are found and linked,
// self-modifying code, the run loop that switches between compiled code and the exact CPU, idle loops, and the
// helpers compiled code calls. The backend in a64/ emits the code.

#include "jit-internal.h"
#ifdef TDO_DSP_JIT
#include "dsp-jit.h"
#endif

#include <stdio.h>
#include <sys/mman.h>
#include "codemem.h"
#include <unistd.h>

// Settings from the environment for finding faults: ARQ_3DO_SMCLOG logs writes to compiled code, ARQ_3DO_DUMP=<directory>
// writes each block's host code there, ARQ_3DO_PERFMAP writes a perf map, ARQ_3DO_STATS prints counts at the end, and
// ARQ_3DO_STEP=<hex mask of InstKind bits> leaves those kinds to the exact CPU too, to find which one compiled code
// gets wrong. ARQ_3DO_CODE_MB=n: that much code memory, to have slots reclaimed often.
static struct {
	bool read, smcLog, stats;
	const char* dumpDir;
	FILE* perfMap;
	int stepMask, codeMb;
} debug;

static void readDebugSettings(void) {
	if (debug.read) {
		return;
	}
	debug.read = true;
	debug.smcLog = getenv("ARQ_3DO_SMCLOG") != NULL;
	debug.stats = getenv("ARQ_3DO_STATS") != NULL;
	debug.dumpDir = getenv("ARQ_3DO_DUMP");
	debug.stepMask = getenv("ARQ_3DO_STEP") ? (int) strtol(getenv("ARQ_3DO_STEP"), NULL, 16) : 0;
	debug.codeMb = getenv("ARQ_3DO_CODE_MB") ? (int) strtol(getenv("ARQ_3DO_CODE_MB"), NULL, 10) : 0;
	if (getenv("ARQ_3DO_PERFMAP")) {
		char path[64];
		snprintf(path, sizeof(path), "/tmp/perf-%d.map", (int) getpid());
		debug.perfMap = fopen(path, "w");
	}
}

enum {
	PAGE_SHIFT = 8,
	PATCH_THRESHOLD = 2,
	SPLIT_THRESHOLD = 2,
	// Shape changes up to this many frames apart still count together
	REWRITE_FRAMES = 1200,
	// How many forms a rewritten word can go through before it is compiled as it stands
	FORM_DROP_LIMIT = 8,
	// Times a block's start is stepped through before it's compiled
	COMPILE_AFTER = 2,
	// Times something is due inside a block, within CAREFUL_FRAMES frames, before it gets a careful copy
	CAREFUL_AFTER = 8,
	CAREFUL_FRAMES = 60,
	// At most this share of the code memory goes to careful copies between flushes
	CAREFUL_SHARE = 3,
};

bool jitAvailable(void) { return true; }

int codeKindOf(uint32_t address) { return address < TDO_RAM_SIZE - 8 ? CODE_RAM : CODE_NONE; }

static uint32_t hashBlock(uint32_t key) { return ((key ^ (key >> 16)) * 0x9E3779B1u >> 16) & (BLOCK_HASH_SIZE - 1); }

static struct Block* compileBlock(struct Tdo* t, uint32_t pc, struct Block* parent);

// Returns the block starting at a key, or NULL.
static struct Block* findBlock(struct Jit* jit, uint32_t key) {
	struct Block* block = jit->hash[hashBlock(key)];
	for (; block; block = block->hashNext) {
		if (block->pc == key) {
			return block;
		}
	}
	return NULL;
}

// A valid block (not a careful copy) whose instructions run through pc, other than one starting
// there.
static const struct Block* blockWithin(struct Jit* jit, uint32_t pc) {
	uint32_t const width = 4;
	for (uint32_t back = 1; back < MAX_BLOCK_INSTS && back * width <= pc; ++back) {
		const struct Block* block = findBlock(jit, pc - back * width);
		if (block && block->valid && !block->careful && block->end > pc) {
			return block;
		}
	}
	return NULL;
}

// The policy of the work RAM kilobyte an offset is in, or NULL elsewhere.
static struct PagePolicy* pagePolicy(struct Jit* jit, int kind, uint32_t offset) {
	if (kind != CODE_RAM) {
		return NULL;
	}
	return &jit->policy[(offset >> 2) >> 8];
}

// How a block depends on a word it covers: its bits are compiled in, it's a patchable load or
// store, it's checked when it runs, or it's one of the two words past the end that are only
// prefetched.
static void markWords(uint8_t* map, struct Block* block, uint32_t from, uint32_t to) {
	for (uint32_t offset = from; offset < to; offset += 4) {
		if (offset >= block->bodyStop) {
			if (!map[offset >> 2]) {
				map[offset >> 2] = CODE_MAP_TAIL;
			}
			continue;
		}
		uint32_t index = (offset - (block->start & ~3u)) >> 2;
		bool patchable = index < 64 && (block->patchable >> index) & 1;
		bool polymorphic = index < 64 && (block->polymorphic >> index) & 1;
		if (polymorphic) {
			if (!map[offset >> 2] || map[offset >> 2] == CODE_MAP_TAIL) {
				map[offset >> 2] = CODE_MAP_CHECKED;
			}
		} else if (patchable) {
			if (map[offset >> 2] != CODE_MAP_BAKED) {
				map[offset >> 2] = CODE_MAP_PATCHABLE;
			}
		} else {
			map[offset >> 2] = CODE_MAP_BAKED;
		}
	}
}

// Blocks are also listed by the guest memory pages they cover, so a write can find the blocks it
// lands in without looking at all of them.
static void addPages(struct Jit* jit, struct Block* block) {
	int kind = block->codeKind;
	if (!jit->pages[kind]) {
		return;
	}
	for (uint32_t page = block->start >> PAGE_SHIFT; page <= (block->stop - 1) >> PAGE_SHIFT; ++page) {
		struct PageNode* node = malloc(sizeof(*node));
		node->block = block;
		node->next = jit->pages[kind][page];
		jit->pages[kind][page] = node;
	}
	uint8_t* map = jit->t->ramCode;
	if (map) {
		markWords(map, block, block->start & ~3u, block->stop);
	}
}

// Brackets a backend's writes to the code memory. Only memory that code runs from is switched:
// a host that refused it may fault the switch.
#define WRITE_CODE(jit, write) \
	do { \
		if ((jit)->backend != &jitOpsBackend) { \
			codeMemWrite(); \
		} \
		write; \
		if ((jit)->backend != &jitOpsBackend) { \
			codeMemRun(); \
		} \
	} while (0)

// Points jumps into a block that is going away back at their stubs, which look the target up.
static void unlinkIncoming(struct Jit* jit, struct Block* block) {
	for (struct Link* link = block->incoming; link; link = link->nextIncoming) {
		WRITE_CODE(jit, jit->backend->patchJump(link->site, link->stub));
		link->to = NULL;
	}
	block->incoming = NULL;
}

// Also takes a block that is going away off the lists of the blocks it jumps to.
static void removeOutgoing(struct Jit* jit, struct Block* block) {
	for (int i = 0; i < block->outCount; ++i) {
		struct Link* link = &block->out[i];
		if (!link->to) {
			continue;
		}
		// Points the exit back at its stub, so a revived block links afresh.
		WRITE_CODE(jit, jit->backend->patchJump(link->site, link->stub));
		struct Link** prev = &link->to->incoming;
		while (*prev && *prev != link) {
			prev = &(*prev)->nextIncoming;
		}
		if (*prev) {
			*prev = link->nextIncoming;
		}
		link->to = NULL;
	}
}

// Makes a block unreachable: no jump leads to it and no lookup finds it. Its code stays in place
// until the next flush, since the CPU may be inside it.
// Counts a block's code in its slot's bytes in use, or no longer.
static void countLive(struct Jit* jit, const struct Block* block, bool live) {
	if (!jit->slotCount || !block->entry || block->entry < jit->codeStart) {
		return;
	}
	struct CodeSlot* slot = &jit->slots[(size_t) (block->entry - jit->codeStart) / JIT_SLOT];
	uint64_t const bytes = live ? block->codeBytes : (slot->live < block->codeBytes ? slot->live : block->codeBytes);
	slot->live = live ? slot->live + bytes : slot->live - bytes;
	jit->liveBytes = live ? jit->liveBytes + bytes : jit->liveBytes - (jit->liveBytes < bytes ? jit->liveBytes : bytes);
	if (jit->liveBytes > jit->peakLiveBytes) {
		jit->peakLiveBytes = jit->liveBytes;
	}
}

// An empty lookup entry: no key a branch makes but ~0u, and that one reaches the miss path.
static void emptyLookup(struct Jit* jit, struct LookupEntry* entry) {
	entry->key = ~0u;
	entry->entry = jit->lookupMiss;
}

static void removeBlock(struct Jit* jit, struct Block* block) {
	if (!block->valid) {
		return;
	}
	block->valid = false;
	countLive(jit, block, false);
	unlinkIncoming(jit, block);
	removeOutgoing(jit, block);
	if (block->twin) {
		removeBlock(jit, block->twin);
		block->twin->parent = NULL;
		block->twin = NULL;
	}
	uint32_t key = block->pc;
	if (block->cached) {
		struct Block** prev = &jit->hash[hashBlock(key)];
		while (*prev && *prev != block) {
			prev = &(*prev)->hashNext;
		}
		if (*prev) {
			*prev = block->hashNext;
		}
		struct LookupEntry* entry = &jit->lookup[lookupHash(key)];
		if (entry->key == key && entry->entry == block->entry) {
			emptyLookup(jit, entry);
		}
		if (block->bytes) {
			uint32_t h = hashBlock(key);
			block->dormantNext = jit->dormant[h];
			jit->dormant[h] = block;
		}
	}
	// Code memory is only reclaimed by a flush, so a block can finish running after it has been
	// removed.
}

// Frees every block and list, for a flush or at shutdown.
static void freeAll(struct Jit* jit) {
	for (int kind = 0; kind < CODE_KINDS; ++kind) {
		if (!jit->pages[kind]) {
			continue;
		}
		for (uint32_t page = 0; page < jit->pageCount[kind]; ++page) {
			struct PageNode* node = jit->pages[kind][page];
			while (node) {
				struct PageNode* next = node->next;
				free(node);
				node = next;
			}
			jit->pages[kind][page] = NULL;
		}
	}
	struct Block* block = jit->allBlocks;
	while (block) {
		struct Block* next = block->allNext;
		free(block->sites);
		free(block->bytes);
		free(block->out);
		free(block->entries);
		free(block);
		block = next;
	}
	jit->allBlocks = NULL;
	memset(jit->hash, 0, sizeof(jit->hash));
	memset(jit->dormant, 0, sizeof(jit->dormant));
}

// Puts a block in its slot's lists, in the order of its body and of its cold code: always the last
// so far within a stretch, but a stretch laid out in another's room for bodies puts cold code below
// code already there (jit-layout.h). A block whose body is in the cold code (a careful copy, where
// the backend keeps them apart) is found by that alone.
static void insertRange(struct Block*** list, size_t* count, size_t* cap, struct Block* block, bool cold) {
	if (*count == *cap) {
		*cap = *cap ? *cap * 2 : 256;
		*list = realloc(*list, *cap * sizeof(**list));
	}
	size_t at = *count;
	while (at && (cold ? (*list)[at - 1]->cold > block->cold : (*list)[at - 1]->entry > block->entry)) {
		--at;
	}
	memmove(&(*list)[at + 1], &(*list)[at], (*count - at) * sizeof(**list));
	(*list)[at] = block;
	++*count;
}

static void addRanges(struct Jit* jit, struct Block* block) {
	if (!block->cold || !jit->backend->coldSide(jit, block->entry)) {
		struct CodeSlot* slot = &jit->slots[(size_t) (block->entry - jit->codeStart) / JIT_SLOT];
		insertRange(&slot->hot, &slot->hotCount, &slot->hotCap, block, false);
	}
	if (block->cold) {
		struct CodeSlot* slot = &jit->slots[(size_t) (block->cold - jit->codeStart) / JIT_SLOT];
		insertRange(&slot->cold, &slot->coldCount, &slot->coldCap, block, true);
	}
}

static int slotOf(const struct Jit* jit, const uint8_t* p) {
	return (int) ((size_t) (p - jit->codeStart) / JIT_SLOT);
}

// Adds a block to those going away with a slot, once.
static void evictBlock(struct Jit* jit, struct Block* block) {
	if (block->evicting) {
		return;
	}
	if (jit->evictedCount == jit->evictedCap) {
		jit->evictedCap = jit->evictedCap ? jit->evictedCap * 2 : 1024;
		jit->evicted = realloc(jit->evicted, (size_t) jit->evictedCap * sizeof(*jit->evicted));
	}
	block->evicting = true;
	jit->evicted[jit->evictedCount++] = block;
}

// Takes a block going away off a slot's list it is on (one in another slot than the one reclaimed,
// with its careful copy or the block it copies).
static void dropRange(struct Block** list, size_t* count, const struct Block* block) {
	for (size_t i = 0; i < *count; ++i) {
		if (list[i] == block) {
			memmove(&list[i], &list[i + 1], (*count - i - 1) * sizeof(*list));
			--*count;
			return;
		}
	}
}

// Takes the blocks going away off the pages they were listed on, a page at a time, and marks the
// words they covered again from the blocks still there.
static void dropPages(struct Jit* jit) {
	jit->evictPageCount = 0;
	for (int i = 0; i < jit->evictedCount; ++i) {
		struct Block* block = jit->evicted[i];
		int kind = block->codeKind;
		if (!jit->pages[kind] || block->stop <= block->start) {
			continue;
		}
		for (uint32_t page = block->start >> PAGE_SHIFT; page <= (block->stop - 1) >> PAGE_SHIFT && page < jit->pageCount[kind]; ++page) {
			if (jit->evictPageCount == jit->evictPageCap) {
				jit->evictPageCap = jit->evictPageCap ? jit->evictPageCap * 2 : 256;
				jit->evictPages = realloc(jit->evictPages, (size_t) jit->evictPageCap * sizeof(*jit->evictPages));
			}
			jit->evictPages[jit->evictPageCount++] = (uint32_t) kind << 24 | page;
		}
	}
	for (int i = 0; i < jit->evictPageCount; ++i) {
		uint32_t const at = jit->evictPages[i];
		bool seen = false;
		for (int j = 0; j < i && !seen; ++j) {
			seen = jit->evictPages[j] == at;
		}
		if (seen) {
			continue;
		}
		int const kind = (int) (at >> 24);
		uint32_t const page = at & 0xFFFFFF;
		uint32_t const base = page << PAGE_SHIFT;
		uint32_t const top = base + (1 << PAGE_SHIFT);
		uint32_t from = top;
		uint32_t to = base;
		struct PageNode** prev = &jit->pages[kind][page];
		while (*prev) {
			struct PageNode* node = *prev;
			struct Block* block = node->block;
			if (block->evicting) {
				uint32_t f = block->start & ~3u;
				from = f < from ? (f < base ? base : f) : from;
				to = block->stop > to ? (block->stop > top ? top : block->stop) : to;
				*prev = node->next;
				free(node);
				continue;
			}
			prev = &node->next;
		}
		uint8_t* map = jit->t->ramCode;
		if (!map || from >= to) {
			continue;
		}
		memset(&map[from >> 2], 0, (to - from + 3) >> 2);
		for (struct PageNode* node = jit->pages[kind][page]; node; node = node->next) {
			uint32_t f = node->block->start & ~3u;
			uint32_t t = node->block->stop;
			f = f < from ? from : f;
			t = t > to ? to : t;
			if (f < t) {
				markWords(map, node->block, f, t);
			}
		}
	}
}

// Throws away every block with code in a slot, with its careful copy or the block it copies, so
// nothing leads into the slot any more and it can be laid out again. Jumps into those blocks from
// others are pointed back at their stubs, as when a block's code changes. The slot's lists hold
// all its blocks, removed ones too, so only those are looked at.
static void evictSlot(struct Jit* jit, int victim) {
	struct CodeSlot* const slot = &jit->slots[victim];
	jit->evictedCount = 0;
	for (size_t i = 0; i < slot->hotCount; ++i) {
		evictBlock(jit, slot->hot[i]);
	}
	for (size_t i = 0; i < slot->coldCount; ++i) {
		evictBlock(jit, slot->cold[i]);
	}
	int const inSlot = jit->evictedCount;
	// A block and its careful copy go together: each points at the other.
	for (int i = 0; i < jit->evictedCount; ++i) {
		struct Block* block = jit->evicted[i];
		if (block->twin) {
			evictBlock(jit, block->twin);
		}
		if (block->parent) {
			evictBlock(jit, block->parent);
		}
	}
	for (int i = 0; i < jit->evictedCount; ++i) {
		struct Block* block = jit->evicted[i];
		removeBlock(jit, block);
		// Off the dormant list it may wait on
		struct Block** prev = &jit->dormant[hashBlock(block->pc)];
		while (*prev && *prev != block) {
			prev = &(*prev)->dormantNext;
		}
		if (*prev) {
			*prev = block->dormantNext;
		}
	}
	// The slot's lists empty, and those of the few blocks from other slots that go with them
	slot->hotCount = 0;
	slot->coldCount = 0;
	slot->live = 0;
	for (int i = inSlot; i < jit->evictedCount; ++i) {
		struct Block* block = jit->evicted[i];
		struct CodeSlot* other = &jit->slots[slotOf(jit, block->entry)];
		dropRange(other->hot, &other->hotCount, block);
		if (block->cold) {
			other = &jit->slots[slotOf(jit, block->cold)];
			dropRange(other->cold, &other->coldCount, block);
		}
	}
	dropPages(jit);
	for (int i = 0; i < jit->evictedCount; ++i) {
		struct Block* block = jit->evicted[i];
		if (block->allPrev) {
			block->allPrev->allNext = block->allNext;
		} else {
			jit->allBlocks = block->allNext;
		}
		if (block->allNext) {
			block->allNext->allPrev = block->allPrev;
		}
		free(block->sites);
		free(block->bytes);
		free(block->out);
		free(block->entries);
		free(block);
	}
	// Whatever else still points into the slot's code
	uint8_t* const lo = jit->codeStart + (size_t) victim * JIT_SLOT;
	uint8_t* const hi = lo + JIT_SLOT;
	for (int i = 0; i < LOOKUP_SIZE; ++i) {
		uint8_t* entry = jit->lookup[i].entry;
		if (entry >= lo && entry < hi) {
			emptyLookup(jit, &jit->lookup[i]);
		}
	}
	memset(jit->siteCache, 0, sizeof(jit->siteCache));
	++jit->reclaims;
	++jit->codeEpoch;
	jit->evictedCount = 0;
}

// The code memory is full: the slot whose blocks still in use take the fewest bytes is emptied, as
// a game that keeps compiling (a 2004 3D open-world action game rewrites code in its RAM all the
// time) leaves most of the code memory to blocks thrown away since. Neither the slot being filled
// nor that of a block whose careful copy is being compiled can go.
uint8_t* jitReclaimSlot(struct Jit* jit) {
	int const used = (int) ((size_t) (jit->freshNext - jit->codeStart) / JIT_SLOT);
	if (used < 2 || used > jit->slotCount) {
		return NULL;
	}
	int pinned = -1;
	int pinnedCold = -1;
	if (jit->pinned) {
		pinned = slotOf(jit, jit->pinned->entry);
		pinnedCold = jit->pinned->cold ? slotOf(jit, jit->pinned->cold) : -1;
	}
	int victim = -1;
	for (int i = 0; i < used; ++i) {
		if (i == jit->currentSlot || i == pinned || i == pinnedCold) {
			continue;
		}
		if (victim < 0 || jit->slots[i].live < jit->slots[victim].live) {
			victim = i;
		}
	}
	if (victim < 0) {
		return NULL;
	}
	evictSlot(jit, victim);
	return jit->codeStart + (size_t) victim * JIT_SLOT;
}

// Removes the blocks whose instructions overlap [start, stop). Returns true if one of them holds
// currentOffset.
static bool removeBlocks(struct Tdo* t, int kind, uint32_t start, uint32_t stop, uint32_t currentOffset) {
	struct Jit* jit = t->jit;
	bool current = false;
	uint8_t* map = t->ramCode;
	for (uint32_t page = start >> PAGE_SHIFT; page <= (stop - 1) >> PAGE_SHIFT && page < jit->pageCount[kind]; ++page) {
		uint32_t base = page << PAGE_SHIFT;
		uint32_t top = base + (1 << PAGE_SHIFT);
		// The part of the page the dropped blocks covered.
		uint32_t dirtyFrom = top;
		uint32_t dirtyTo = base;
		struct PageNode** prev = &jit->pages[kind][page];
		while (*prev) {
			struct PageNode* node = *prev;
			struct Block* block = node->block;
			if (block->valid && block->start < stop && block->bodyStop > start) {
				if (currentOffset >= block->start && currentOffset < block->bodyStop) {
					current = true;
				}
				removeBlock(jit, block);
			}
			if (!block->valid) {
				uint32_t from = block->start & ~3u;
				if (from < dirtyFrom) {
					dirtyFrom = from < base ? base : from;
				}
				if (block->stop > dirtyTo) {
					dirtyTo = block->stop > top ? top : block->stop;
				}
				*prev = node->next;
				free(node);
				continue;
			}
			prev = &node->next;
		}
		// Words there stay marked while a remaining block still covers them. Marks combine by
		// priority, so marking just this part again gives the same result as marking the whole
		// page.
		if (map && dirtyFrom < dirtyTo) {
			memset(&map[dirtyFrom >> 2], 0, (dirtyTo - dirtyFrom + 3) >> 2);
			for (struct PageNode* node = jit->pages[kind][page]; node; node = node->next) {
				uint32_t from = node->block->start & ~3u;
				uint32_t to = node->block->stop;
				from = from < dirtyFrom ? dirtyFrom : from;
				to = to > dirtyTo ? dirtyTo : to;
				if (from < to) {
					markWords(map, node->block, from, to);
				}
			}
		}
	}
	return current;
}

// Returns the bits of an ARM instruction that compiled code can read from its word when it runs: a
// load or store's offset and direction, a data-processing constant, or the amount of a
// data-processing LSL. Returns 0 for none.
static uint32_t patchField(uint32_t opcode) {
	if ((opcode >> 28) == 0xF) {
		return 0;
	}
	// LDR/STR, word or byte, with an immediate offset.
	if ((opcode & 0x0E000000) == 0x04000000) {
		return 0x800FFF;
	}
	// Not MSR or the other instructions in that encoding space, and not a write to the PC.
	if ((opcode & 0x01900000) == 0x01000000 || ((opcode >> 12) & 0xF) == 15) {
		return 0;
	}
	if ((opcode & 0x0E000000) == 0x02000000) {
		return 0xFFF;
	}
	if ((opcode & 0x0E000070) == 0) {
		return 0xF80;
	}
	return 0;
}

// Notes what the words of a block hold, to tell later writes that change them
static void noteWords(struct Jit* jit, const struct Block* block) {
	memcpy(&jit->smcWord[block->start >> 2], &jit->t->ram[block->start >> 2], block->stop - block->start);
}

struct Site* jitRecordSite(struct Block* block, uint32_t offset, uint32_t pc) {
	if (block->siteCount == block->siteCap) {
		block->siteCap = block->siteCap ? block->siteCap * 2 : 8;
		block->sites = realloc(block->sites, (size_t) block->siteCap * sizeof(*block->sites));
	}
	block->sites[block->siteCount] = (struct Site) { offset, pc, NO_RESUME, 0 };
	return &block->sites[block->siteCount++];
}

// The instruction compiled code called out for, from the return address. Each block's sites are in code order.
static const struct SiteCacheEntry* findSite(struct Jit* jit, uint8_t* ret) {
	struct SiteCacheEntry* cached = &jit->siteCache[((uintptr_t) ret >> jit->codeAlign) & (SITE_CACHE_SIZE - 1)];
	if (cached->ret == ret) {
		return cached;
	}
	struct CodeSlot* slot = &jit->slots[(size_t) (ret - jit->codeStart) / JIT_SLOT];
	bool const coldSide = slot->coldCount && jit->backend->coldSide(jit, ret);
	struct Block** ranges = coldSide ? slot->cold : slot->hot;
	size_t lo = 0, hi = coldSide ? slot->coldCount : slot->hotCount;
	while (hi - lo > 1) {
		size_t const mid = (lo + hi) / 2;
		if ((coldSide ? ranges[mid]->cold : ranges[mid]->entry) < ret) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	struct Block* block = ranges[lo];
	for (int i = 0; i < block->siteCount; ++i) {
		if (block->entry + (int32_t) block->sites[i].offset == ret) {
			*cached = (struct SiteCacheEntry) { ret, block, block->sites[i] };
			return cached;
		}
	}
	abort();
}

// Throws all compiled code away and starts again from the bottom of the code memory
void jitFlush(struct Tdo* t) {
	struct Jit* jit = t->jit;
	if (!jit) {
		return;
	}
	freeAll(jit);
	for (int i = 0; i < jit->slotCount; ++i) {
		jit->slots[i].hotCount = jit->slots[i].coldCount = 0;
		jit->slots[i].live = 0;
	}
	jit->liveBytes = 0;
	++jit->codeEpoch;
	for (int i = 0; i < LOOKUP_SIZE; ++i) {
		emptyLookup(jit, &jit->lookup[i]);
	}
	memset(t->ramCode, 0, sizeof(t->ramCode));
	memset(jit->siteCache, 0, sizeof(jit->siteCache));
	memset(jit->idleSpans, 0, sizeof(jit->idleSpans));
	memset(jit->idleHeads, 0, sizeof(jit->idleHeads));
	memset(jit->idleRejected, 0, sizeof(jit->idleRejected));
	++jit->idleSpanGen;
	memset(jit->seenCount, 0, sizeof(jit->seenCount));
	jit->carefulAtFlush = jit->carefulBytes;
	jit->coldLeft = 0;
	jit->codeNext = jit->codeStart;
	jit->backend->reset(jit);
	++jit->flushes;
}

// A marked word was written. Rewrites are counted, and later compiles decide by that count. A patchable word whose
// operand field alone changed needs nothing done, since its code reads that field from memory as it runs; neither does
// a checked word, or one that is only prefetched. Anything else removes the blocks compiled from the word. (A store
// of compiled code's to a marked word is run by the exact CPU, which then sees if its own block is gone.)
void jitWordWritten(struct Tdo* t, uint32_t offset) {
	struct Jit* jit = t->jit;
	uint8_t const mark = t->ramCode[offset >> 2];
	uint32_t const index = offset >> 2, old = jit->smcWord[index], now = t->ram[index];
	if (!mark || now == old) {
		return;
	}
	uint32_t const field = patchField(now);
	bool const sameShape = field && !((now ^ old) & ~field);
	if (jit->smcCount[index] < 255) {
		++jit->smcCount[index];
	}
	if (!sameShape) {
		uint16_t const frame = (uint16_t) jit->frame;
		if ((uint16_t) (frame - jit->smcShapeFrame[index]) > REWRITE_FRAMES) {
			jit->smcShapes[index] = 0;
		}
		jit->smcShapeFrame[index] = frame;
		if (jit->smcShapes[index] < 255) {
			++jit->smcShapes[index];
		}
	}
	jit->smcWord[index] = now;
	if (mark == CODE_MAP_TAIL || mark == CODE_MAP_CHECKED || (mark == CODE_MAP_PATCHABLE && sameShape)) {
		++jit->patchWrites;
		return;
	}
	++jit->invalidations;
	if (debug.smcLog) {
		fprintf(stderr, "write %06X: %08X -> %08X mark %d\n", offset, old, now, mark);
	}
	removeBlocks(t, CODE_RAM, offset & ~3u, (offset & ~3u) + 4, ~0u);
}

void jitChanged(struct Tdo* t, uint32_t offset, uint32_t size) {
	struct Jit* jit = t->jit;
	if (!jit || !size || offset >= TDO_RAM_SIZE) {
		return;
	}
	uint32_t const stop = size > TDO_RAM_SIZE - offset ? TDO_RAM_SIZE : offset + size;
	for (uint32_t page = offset >> PAGE_SHIFT; page <= (stop - 1) >> PAGE_SHIFT; ++page) {
		if (!jit->pages[CODE_RAM][page]) {
			continue;
		}
		for (uint32_t at = page << PAGE_SHIFT; at < (page + 1) << PAGE_SHIFT; at += 4) {
			if (t->ramCode[at >> 2]) {
				jitWordWritten(t, at);
			}
		}
	}
}

// Enters a block in the hash table, and in the small direct-mapped table the dispatcher tries
// first.
static void registerBlock(struct Jit* jit, struct Block* block) {
	uint32_t key = block->pc;
	uint32_t h = hashBlock(key);
	block->hashNext = jit->hash[h];
	jit->hash[h] = block;
	struct LookupEntry* entry = &jit->lookup[lookupHash(key)];
	*entry = (struct LookupEntry) { key, block->ahead, block->entry };
	addPages(jit, block);
}

// Loads and stores compiled to read their offset at run time may come back with a different offset.
static bool sameCode(const struct Block* block, const uint8_t* code) {
	uint32_t size = block->bodyStop - block->start;
	if (!block->patchable) {
		return !memcmp(code, block->bytes, size);
	}
	for (uint32_t i = 0; i < size / 4; ++i) {
		uint32_t now;
		uint32_t then;
		memcpy(&now, code + i * 4, 4);
		memcpy(&then, block->bytes + i * 4, 4);
		uint32_t ignored = i < 64 && ((block->patchable >> i) & 1) ? patchField(then) : 0;
		if ((now ^ then) & ~ignored) {
			return false;
		}
	}
	return true;
}

// Whether the game keeps changing a word into other instructions as it runs.
static bool reshaped(struct Jit* jit, int kind, uint32_t address) {
	if (kind != CODE_RAM) {
		return false;
	}
	return jit->smcShapes[(address >> 2)] >= SPLIT_THRESHOLD;
}

// A rewritten word's known forms are kept in a small hash table.
static struct FormSet* formSet(struct Jit* jit, int kind, uint32_t address) {
	uint32_t index = (address >> 2);
	return &jit->formSets[(index * 0x9E3779B1u) >> (32 - FORM_SET_BITS)];
}

// Whether a word has gone through more forms than the table keeps, so keeping them doesn't pay.
static bool formsKeepChanging(struct Jit* jit, int kind, uint32_t address) {
	struct FormSet* set = formSet(jit, kind, address);
	return set->word == (uint32_t) (address >> 2) + 1 && set->dropped >= FORM_DROP_LIMIT;
}

// A rewritten ARM word is compiled to check which form it holds when it runs. One whose forms keep
// changing too gets a block of its own, so a new form only costs that block. Rewritten Thumb code
// gets blocks of its own that are thrown away when it changes.
static bool alone(struct Jit* jit, int kind, uint32_t address) {
	return reshaped(jit, kind, address) && formsKeepChanging(jit, kind, address);
}

// Whether a rewritten word is compiled for each of its forms: not in a page that does better with
// its words as they stand (PagePolicy).
static bool polyWord(struct Jit* jit, int kind, uint32_t address) {
	if (!reshaped(jit, kind, address)) {
		return false;
	}
	return !pagePolicy(jit, kind, address)->plain;
}

// Whether an instruction is compiled to read its offset or constant when it runs, so one form
// covers them all.
static bool patchableInst(const struct Inst* in) {
	if (!patchField(in->opcode)) {
		return false;
	}
	if (in->kind == I_MEM) {
		return in->op2.isImm && in->rn != 15;
	}
	return in->kind == I_ALU && (in->op2.isImm || (!in->op2.byReg && in->op2.type == SHIFT_LSL));
}

// Whether a block dates from before a word in it became one the game keeps rewriting or patching.
static bool outdated(struct Jit* jit, const struct Block* block) {
	int kind = block->codeKind;
	for (uint32_t address = block->pc; address < block->end; address += 4) {
		// A word compiled for each of its forms checks which one it holds as it runs.
		int i = (address - block->pc) >> 2;
		if (i < 64 && ((block->polymorphic >> i) & 1)) {
			if (!polyWord(jit, kind, address)) {
				return true;
			}
			continue;
		}
		if (polyWord(jit, kind, address)) {
			return true;
		}
		if (i < 64 && !((block->patchable >> i) & 1) && jit->smcCount[(address >> 2)] >= PATCH_THRESHOLD) {
			struct Inst in;
			cpuDecode(&in, address, jit->t->ram[address >> 2]);
			if (patchableInst(&in)) {
				return true;
			}
		}
	}
	return false;
}

// Moves the form the word holds now to the front of those seen there, then decodes them all.
static void learnForms(struct Jit* jit, int kind, uint32_t address, uint32_t opcode, struct Poly* poly) {
	struct FormSet* set = formSet(jit, kind, address);
	uint32_t word = (address >> 2) + 1;
	if (set->word != word) {
		set->word = word;
		set->count = 0;
		set->dropped = 0;
	}
	struct Inst now;
	cpuDecode(&now, address, opcode);
	uint32_t mask = patchableInst(&now) ? ~patchField(opcode) : ~0u;
	int at = 0;
	while (at < set->count && ((set->ops[at] ^ opcode) & mask)) {
		++at;
	}
	if (at == set->count) {
		if (set->count < MAX_FORMS) {
			++set->count;
		} else {
			--at;
			if (set->dropped < 255) {
				++set->dropped;
			}
			struct PagePolicy* policy = pagePolicy(jit, kind, address);
			if (!policy->dropped) {
				policy->dropped = true;
				jit->policyDue = true;
			}
		}
	}
	memmove(&set->ops[1], &set->ops[0], at * sizeof(*set->ops));
	set->ops[0] = opcode;
	poly->count = set->count;
	for (int i = 0; i < set->count; ++i) {
		struct Inst* form = &poly->forms[i];
		cpuDecode(form, address, set->ops[i]);
		form->patchable = patchableInst(form);
		poly->masks[i] = form->patchable ? ~patchField(form->opcode) : ~0u;
	}
}

// Keeps a block from being brought back (revive), as when it is out of date.
static void forgetBytes(struct Block* block) {
	free(block->bytes);
	block->bytes = NULL;
}

// A block whose code was copied away and back again doesn't need recompiling.
static struct Block* revive(struct Tdo* t, uint32_t key) {
	struct Jit* jit = t->jit;
	struct Block** prev = &jit->dormant[hashBlock(key)];
	for (; *prev; prev = &(*prev)->dormantNext) {
		struct Block* block = *prev;
		if (block->pc != key || block->idleHead != jitIsIdleHead(jit, key) || !block->bytes ||
				!sameCode(block, (const uint8_t*) &t->ram[key >> 2]) || outdated(jit, block)) {
			continue;
		}
		*prev = block->dormantNext;
		block->valid = true;
		countLive(jit, block, true);
		noteWords(jit, block);
		registerBlock(jit, block);
		++jit->revived;
		return block;
	}
	return NULL;
}

// What an instruction costs at most, with what it makes the next fetch cost
static int worstCost(const struct Inst* in) {
	int const words = __builtin_popcount(in->list);
	switch (in->kind) {
	case I_ALU:
		return FETCH + (!in->op2.isImm && in->op2.byReg ? IDLE + LATE_IDLE : 0) + (in->rd == 15 ? FIRST + NEXT : 0);
	case I_MUL:
		return FETCH + 16 * IDLE + LATE_IDLE;
	case I_MEM:
		return FETCH + FIRST + IDLE + LATE_ACCESS + (in->rd == 15 ? FIRST + NEXT : 0);
	case I_BLOCK:
		return FETCH + FIRST + NEXT * words + IDLE + LATE_ACCESS + FIRST + NEXT;
	default:
		return FETCH + FIRST + NEXT + LATE_ACCESS;
	}
}

int jitCost(const struct Inst* in) {
	if (!in->poly) {
		return worstCost(in);
	}
	int most = 0;
	for (int i = 0; i < in->poly->count; ++i) {
		int const cost = worstCost(&in->poly->forms[i]);
		most = cost > most ? cost : most;
	}
	return most;
}

// Whether careful copies have taken their share of the code memory since it was last emptied.
static bool carefulFull(const struct Jit* jit) {
	return jit->carefulBytes - jit->carefulAtFlush > jit->codeSize / CAREFUL_SHARE;
}

// Returns a block's careful copy, compiled the first time one of its checks fires, or NULL if
// there's no room before the next flush.
static struct Block* twinOf(struct Tdo* t, struct Block* block) {
	if (block->twin && !block->twin->valid) {
		block->twin->parent = NULL;
		block->twin = NULL;
	}
	if (!block->twin) {
		block->twin = compileBlock(t, block->pc, block);
		if (block->twin) {
			block->twin->parent = block;
		}
	}
	return block->twin;
}

// Patches a block's exit to jump straight to its target, now that the target exists.
static void linkExit(struct Jit* jit, struct Link* link, struct Block* target) {
	if (!link->from->valid || link->to || !target->valid || link->formMiss) {
		return;
	}
	if (link->careful && link->index >= target->count) {
		return;
	}
	link->to = target;
	link->nextIncoming = target->incoming;
	target->incoming = link;
	WRITE_CODE(jit, jit->backend->patchJump(link->site, link->careful ? target->entries[link->index] : target->entry));
}

static void idleSpan(struct Jit* jit, const struct Block* block, const struct Inst* last);

// parent: for a block's careful copy, the block itself, whose instructions it compiles the same way
static struct Block* compileBlock(struct Tdo* t, uint32_t pc, struct Block* parent) {
	struct Jit* jit = t->jit;
	bool const careful = parent != NULL;
	struct Inst insts[MAX_BLOCK_INSTS];
	static struct Poly poly;      // (a rewritten word is the last of its block, so there is only one)
	uint64_t polymorphic = 0, patchable = 0;
	int const kind = CODE_RAM;
	int count = 0;
	bool ends = false;
	for (uint32_t address = pc; count < MAX_BLOCK_INSTS && !ends; address += 4) {
		if (count && (codeKindOf(address) == CODE_NONE || (careful && address == parent->end) ||
				(!careful && (alone(jit, kind, address) || alone(jit, kind, address - 4))))) {
			break;
		}
		struct Inst* in = &insts[count];
		cpuDecode(in, address, t->ram[address >> 2]);
		ends = cpuEndsBlock(in) || jitStepOnly(in);
		if (careful ? parent->polymorphic >> count & 1 : polyWord(jit, kind, address)) {
			learnForms(jit, kind, address, in->opcode, &poly);
			in->poly = &poly;
			polymorphic |= 1ull << count;
			ends = true;
		} else if (careful ? parent->patchable >> count & 1 : patchableInst(in) && jit->smcCount[address >> 2] >= PATCH_THRESHOLD) {
			in->patchable = true;
			patchable |= 1ull << count;
		}
		++count;
	}
	// A block that just stops does so after an instruction with nothing late, if it has one, so that it can be linked
	if (!ends && !careful) {
		int shorter = count;
		while (shorter && jitLate(&insts[shorter - 1])) {
			--shorter;
		}
		count = shorter ? shorter : count;
		patchable &= count < 64 ? (1ull << count) - 1 : ~0ull;
	}

	struct Block* block = calloc(1, sizeof(*block));
	if (!block) {
		return NULL;
	}
	block->pc = block->start = pc;
	block->end = block->bodyStop = pc + (uint32_t) count * 4;
	block->stop = block->end + 8 > TDO_RAM_SIZE ? TDO_RAM_SIZE : block->end + 8;
	block->careful = careful;
	block->patchable = patchable;
	block->polymorphic = polymorphic;
	block->count = count;
	block->codeKind = kind;
	block->valid = true;
	block->idleHead = !careful && jitIsIdleHead(jit, pc);
	noteWords(jit, block);
	if (careful) {
		block->entries = calloc((size_t) count, sizeof(*block->entries));
	}
	// A full code memory reclaims a slot to make room, but not the one the block this copies is in
	jit->pinned = parent;
	bool compiled;
	WRITE_CODE(jit, compiled = jit->backend->compile(jit, block, insts, count));
	jit->pinned = NULL;
	if (!compiled) {
		free(block->sites);
		free(block->out);
		free(block->entries);
		free(block);
		return NULL;
	}
	if (!careful) {
		idleSpan(jit, block, &insts[count - 1]);
	}
	addRanges(jit, block);
	countLive(jit, block, true);
	block->allNext = jit->allBlocks;
	if (jit->allBlocks) {
		jit->allBlocks->allPrev = block;
	}
	jit->allBlocks = block;
	if (careful) {
		// Reached only from its block's checks and the run loop, but thrown away with the code like any block
		addPages(jit, block);
	} else {
		block->cached = true;
		block->bytes = malloc(block->bodyStop - block->start);
		if (block->bytes) {
			memcpy(block->bytes, &t->ram[pc >> 2], block->bodyStop - block->start);
		}
		registerBlock(jit, block);
	}
	++jit->compiled;
	if (debug.dumpDir) {
		char path[512];
		snprintf(path, sizeof(path), "%s/%06X%s.bin", debug.dumpDir, pc, careful ? "c" : "");
		FILE* f = fopen(path, "wb");
		if (f) {
			fwrite(block->entry, 1, (size_t) ((careful ? jit->coldNext : jit->codeNext) - block->entry), f);
			fclose(f);
		}
	}
	return block;
}

void jitNameCode(const void* start, const void* end, const char* name) {
	if (debug.perfMap) {
		fprintf(debug.perfMap, "%lx %lx %s\n", (unsigned long) (uintptr_t) start, (unsigned long) ((uintptr_t) end - (uintptr_t) start), name);
		fflush(debug.perfMap);
	}
}

void jitNameBlock(const struct Block* block, const void* bodyEnd, const void* cold, const void* end) {
	if (debug.perfMap) {
		char name[32];
		snprintf(name, sizeof(name), "b%06X%s", block->pc, block->careful ? ".careful" : "");
		jitNameCode(block->entry, bodyEnd, name);
		if (!block->careful) {
			snprintf(name, sizeof(name), "b%06X.cold", block->pc);
			jitNameCode(cold, end, name);
		}
	}
}

// The block at an address: an existing one, one brought back unchanged from before a rewrite, or a new one. Code met
// for the first times is stepped through, and compiled when it comes round again.
static struct Block* getBlock(struct Tdo* t, uint32_t pc) {
	struct Jit* jit = t->jit;
	struct Block* block = findBlock(jit, pc);
	block = block ? block : revive(t, pc);
	if (block) {
		return block;
	}
	uint8_t* const seen = &jit->seenCount[lookupHash(pc)];
	if (*seen < COMPILE_AFTER) {
		++*seen;
		jit->coldPc = pc;
		jit->coldLeft = MAX_BLOCK_INSTS;
		return NULL;
	}
	block = compileBlock(t, pc, NULL);
	if (!block) {
		jitFlush(t);
		block = compileBlock(t, pc, NULL);
	}
	return block;
}

bool jitIsIdleHead(const struct Jit* jit, uint32_t key) {
	for (int i = 0; i < IDLE_HEADS; ++i) {
		if (jit->idleHeads[i].key == key) {
			return true;
		}
	}
	return false;
}

// A block that becomes an idle loop's head, or no longer is one, is compiled again.
static void idleRecompile(struct Jit* jit, uint32_t key) {
	struct Block* block = findBlock(jit, key);
	if (block) {
		removeBlock(jit, block);
	}
}

// Counts a probe or a skip at a head; one that keeps probing without ever skipping stops being a
// head.
static void idleHeadCount(struct Jit* jit, uint32_t r15, bool probe) {
	uint32_t key = r15 - 4;
	for (int i = 0; i < IDLE_HEADS; ++i) {
		if (jit->idleHeads[i].key != key) {
			continue;
		}
		if (!probe) {
			++jit->idleHeads[i].skips;
		} else if (++jit->idleHeads[i].probes >= IDLE_GIVE_UP && !jit->idleHeads[i].skips) {
			jit->idleHeads[i].key = 0;
			jit->idleRejected[jit->idleRejectedNext] = key;
			jit->idleRejectedNext = (jit->idleRejectedNext + 1) % IDLE_HEADS;
			idleRecompile(jit, key);
		}
		return;
	}
}

// A block ending in a branch back to an earlier block, or a conditional one back to its own
// start (polling a timer): a loop that may be idle.
static void idleSpan(struct Jit* jit, const struct Block* block, const struct Inst* last) {
	bool const self = last->cond != COND_AL && last->target == block->pc;
	if (last->kind != I_B || last->link || (last->cond != COND_AL && !self) || (last->target >= block->pc && !self) ||
	    last->address - last->target > IDLE_SPAN_BYTES) {
		return;
	}
	uint32_t head = last->target;
	for (int i = 0; i < IDLE_SPANS; ++i) {
		if (jit->idleSpans[i].head == head) {
			return;
		}
	}
	jit->idleSpans[jit->idleSpanNext] = (typeof(jit->idleSpans[0])) { head, last->address, 0, 0 };
	jit->idleSpanNext = (jit->idleSpanNext + 1) % IDLE_SPANS;
	++jit->idleSpanGen;
}

// Called when events ran in compiled code at block. If that happens often enough in a frame within
// a loop's span, its head becomes an idle head, replacing the one that has skipped least.
static void idleNote(struct Jit* jit, const struct Block* constBlock) {
	struct Block* block = (struct Block*) constBlock;
	if (block->idleSpanGen != jit->idleSpanGen) {
		block->idleSpanGen = jit->idleSpanGen;
		block->idleSpan = 0;
		uint32_t key = block->pc;
		for (int i = 0; i < IDLE_SPANS; ++i) {
			uint32_t head = jit->idleSpans[i].head;
			if (head && key >= head && key <= jit->idleSpans[i].end) {
				block->idleSpan = i + 1;
				break;
			}
		}
	}
	if (!block->idleSpan) {
		return;
	}
	typeof(jit->idleSpans[0])* span = &jit->idleSpans[block->idleSpan - 1];
	if (span->frame != jit->frame) {
		span->frame = jit->frame;
		span->hits = 0;
	}
	if (++span->hits != IDLE_NOMINATE || jitIsIdleHead(jit, span->head)) {
		return;
	}
	for (int i = 0; i < IDLE_HEADS; ++i) {
		if (jit->idleRejected[i] == span->head) {
			return;
		}
	}
	int slot = 0;
	for (int i = 1; i < IDLE_HEADS; ++i) {
		if (jit->idleHeads[i].skips < jit->idleHeads[slot].skips) {
			slot = i;
		}
	}
	uint32_t old = jit->idleHeads[slot].key;
	jit->idleHeads[slot] = (typeof(jit->idleHeads[0])) { span->head, 0, 0 };
	if (old) {
		idleRecompile(jit, old);
	}
	idleRecompile(jit, span->head);
}

// Turns the pages where a word dropped a form plain, throwing their blocks away so they're compiled
// or brought back as they stand.
static void applyPolicies(struct Tdo* t) {
	struct Jit* jit = t->jit;
	jit->policyDue = false;
	for (int page = 0; page < POLICY_PAGES; ++page) {
		struct PagePolicy* policy = &jit->policy[page];
		if (!policy->dropped || policy->plain) {
			continue;
		}
		policy->plain = true;
		int kind = CODE_RAM;
		uint32_t start = page << 10;
		removeBlocks(t, kind, start, start + 1024, ~0u);
	}
}

// At an idle head: goes round with the exact CPU, and when a time round came back with every register as it was,
// having changed nothing in memory and touched no hardware, counts the ones that end before the next thing due
// instead of running them. Returns whether the CPU moved on.
static bool idleCheck(struct Tdo* t) {
	struct Jit* jit = t->jit;
	struct TdoCpu* const cpu = &t->cpu;
	if (t->deadline - cpu->time < 256) {
		return false;
	}
	uint32_t const head = cpu->r[15];
	idleHeadCount(jit, head, true);
	struct TdoCpu before = *cpu;
	t->loop.off = true;
	t->loop.changed = false;
	for (int i = 0; i < IDLE_PROBE_STEPS; ++i) {
		cpuStep(t);
		if (cpu->time >= t->deadline || t->cels.running) {
			break;
		}
		if (cpu->r[15] != head) {
			continue;
		}
		int64_t const turn = cpu->time - before.time, left = t->deadline - 1 - cpu->time;
		if (!t->loop.changed && cpu->idle == before.idle && !memcmp(cpu, &before, offsetof(struct TdoCpu, time))) {
			if (left >= turn) {
				cpu->time += left / turn * turn;
				idleHeadCount(jit, head, false);
				++jit->idleSkips;
			}
			break;
		}
		before = *cpu;
		t->loop.changed = false;
	}
	return true;
}

// An eighth of the RAM the system reports, in whole MiB, from CODE_SIZE_MIN to CODE_SIZE: 16 MiB on
// a Miyoo Mini (128 MB, less what Linux keeps), where a game filling more could leave too little
// for the rest, and 32 MiB from 256 MB up. Nothing is in memory until a game fills it.
static size_t codeSizeFor(void) {
	long const pages = sysconf(_SC_PHYS_PAGES);
	long const pageSize = sysconf(_SC_PAGESIZE);
	if (pages <= 0 || pageSize <= 0) {
		return CODE_SIZE_MIN;
	}
	uint64_t const eighth = (uint64_t) pages * (uint64_t) pageSize / 8 & ~(uint64_t) ((1 << 20) - 1);
	return eighth < CODE_SIZE_MIN ? CODE_SIZE_MIN : eighth > CODE_SIZE ? CODE_SIZE : (size_t) eighth;
}

// What the next fetch costs more than one in sequence
static int late(const struct TdoCpu* cpu) { return cpu->fetchSeq ? 0 : cpu->idle ? LATE_IDLE : LATE_ACCESS; }

// Whether compiled code can go on from here: the memory laid out as usual, an address it is compiled for, no FIQ to
// take and the masks settled, and the pipeline holding what memory holds
static bool compiledMayRun(struct Tdo* t, uint32_t pc) {
	struct TdoCpu const* const cpu = &t->cpu;
	bool const irqOff = cpu->cpsr & PSR_I, fiqOff = cpu->cpsr & PSR_F;
	return t->plainRam && !(pc & 3) && codeKindOf(pc) != CODE_NONE && !t->cels.running && !t->reset &&
		cpu->irqMasked == irqOff && cpu->fiqMasked == fiqOff && (fiqOff || !clioFiqLine(t)) &&
		cpu->prefetch[0] == t->ram[pc >> 2] && cpu->prefetch[1] == t->ram[(pc >> 2) + 1];
}

// Runs compiled code where it can, and the exact CPU for the rest, until something is due
void jitRunLoop(struct Tdo* t) {
	struct Jit* jit = t->jit;
	struct TdoCpu* const cpu = &t->cpu;
	jit->frame = (uint32_t) (t->now / (TDO_CLOCK / 60));
	++t->host.runs;
	if (jit->policyDue) {
		applyPolicies(t);
	}
	t->loop.pc = 1;               // (nowhere)
	t->loop.off = t->loop.seen = false;
	bool stepping = false;        // up to what is due
	bool mid = true;              // at a point no branch chose
	void* resume = NULL;          // a careful copy to go on in, at the instruction its block's check fired at
	while (cpu->time < t->deadline) {
		void* entry = resume;
		resume = NULL;
		if (t->cels.running) {
			celRun(t);
			continue;
		}
		uint32_t const pc = cpu->r[15] - 4;
		if (clioFiqLine(t) && !cpu->fiqMasked) {
			jit->fiqReturn = pc;
		}
		bool step = stepping || !compiledMayRun(t, pc);
		if (!step && jit->coldLeft && pc == jit->coldPc) {
			--jit->coldLeft;
			jit->coldPc += 4;
			step = true;
		}
		if (step) {
			++jit->stepped;
			cpuStep(t);
			continue;
		}
		jit->coldLeft = 0;
		if (jitIsIdleHead(jit, pc) && t->host.headRuns != t->host.runs) {
			t->host.headRuns = t->host.runs;
			if (idleCheck(t)) {
				continue;
			}
		}
		int const extra = late(cpu);
		if (!entry) {
			struct LookupEntry const* const known = &jit->lookup[lookupHash(pc)];
			int32_t ahead = known->ahead;
			if (known->key == pc) {
				entry = known->entry;
			} else {
				bool const back = mid || pc == jit->fiqReturn;
				struct Block* block = back ? findBlock(jit, pc) : NULL;
				// Back from an interrupt or an event in the middle of a block: its careful copy goes on from any
				// instruction; without one, the exact CPU goes on to the block's end
				const struct Block* const within = back && !block ? blockWithin(jit, pc) : NULL;
				if (within) {
					if (within->twin && within->twin->valid && (pc - within->pc) / 4 < (uint32_t) within->twin->count) {
						entry = within->twin->entries[(pc - within->pc) / 4];
						ahead = 0;
					} else {
						jit->coldPc = pc;
						jit->coldLeft = (int) (within->end - pc) / 4;
						continue;
					}
				} else {
					block = block ? block : getBlock(t, pc);
					if (!block) {
						continue;
					}
					entry = block->entry;
					ahead = block->ahead;
				}
			}
			// What is late is known here only: compiled code couldn't take it off again if its first check fired
			if (extra && cpu->time + extra + ahead >= t->deadline) {
				stepping = true;
				continue;
			}
		} else if (cpu->time + extra >= t->deadline) {
			stepping = true;
			continue;
		}
		if (pc == jit->fiqReturn) {
			jit->fiqReturn = 1;
		}
		mid = false;
		cpu->time += extra;
		cpu->fetchSeq = true;
		cpu->idle = false;
		t->host.late = 0;
		t->host.idleMark = 1;
		int const reason = jit->enter(t, entry);
		++jit->exits[reason];
		t->loop.pc = 1;
		if (reason == EXIT_EXACT) {
			cpuRestart(t);
			continue;
		}
		uint32_t const next = t->host.exitPc;
		cpu->r[15] = next + 4;
		cpu->prefetch[0] = cpuCode(t, next);
		cpu->prefetch[1] = cpuCode(t, next + 4);
		cpu->fetchSeq = !t->host.late;
		cpu->idle = t->host.late == LATE_IDLE;
		cpu->irqMasked = cpu->cpsr & PSR_I;
		cpu->fiqMasked = cpu->cpsr & PSR_F;
		if (reason == EXIT_CHECK) {
			idleNote(jit, t->host.exitBlock);
			stepping = true;
		} else if (reason == EXIT_LOOKUP) {
			// Another block took its slot, so it takes the slot back
			struct Block* const target = findBlock(jit, next);
			if (target) {
				jit->lookup[lookupHash(next)] = (struct LookupEntry) { next, target->ahead, target->entry };
			}
		} else {
			struct Link* const link = t->host.exitLink;
			struct Block* const from = link->from;
			uint64_t const epoch = jit->codeEpoch;
			if (link->careful) {
				idleNote(jit, from);
				// A careful copy is made once something was due in a block a few times; until then, and when there is
				// no room for one, the exact CPU steps up to it
				if (!from->twin) {
					if (jit->frame - from->firesFrom > CAREFUL_FRAMES) {
						from->checkFires = 0;
						from->firesFrom = jit->frame;
					}
					if (from->checkFires < CAREFUL_AFTER) {
						++from->checkFires;
					}
				}
				struct Block* twin = NULL;
				if (from->valid && (from->twin || (from->checkFires >= CAREFUL_AFTER && !carefulFull(jit)))) {
					twin = twinOf(t, from);
				}
				if (twin && epoch == jit->codeEpoch && link->index < twin->count) {
					linkExit(jit, link, twin);
					resume = twin->entries[link->index];
				} else {
					stepping = true;
				}
			} else if (link->formMiss) {
				// Compiled again, the block and any other starting at the word learn the form it holds now
				++jit->formMisses;
				forgetBytes(from);
				removeBlock(jit, from);
				struct Block* const at = findBlock(jit, next);
				if (at) {
					forgetBytes(at);
					removeBlock(jit, at);
				}
			} else if (compiledMayRun(t, next) && (findBlock(jit, next) || jit->seenCount[lookupHash(next)] >= COMPILE_AFTER)) {
				struct Block* const target = getBlock(t, next);
				if (target && epoch == jit->codeEpoch) {
					linkExit(jit, link, target);
				}
			}
		}
	}
}

bool jitStepOnly(const struct Inst* in) {
	if (in->cond == 0xF) {
		return false;
	}
	if (debug.stepMask & (1 << in->kind)) {
		return true;
	}
	switch (in->kind) {
	case I_MSR:
	case I_SWI:
	case I_SWP:
	case I_MULL:
	case I_UNDEFINED:
	case I_STUB:
		return true;
	case I_ALU:
		// A write to r15 that restores the CPSR, or a compare into r15; and one with a condition that costs the next fetch
		// time and sets the flags: when a block ends there, whether it ran is told from the flags
		return in->setFlags && (in->rd == 15 || (in->cond != COND_AL && !in->op2.isImm && in->op2.byReg));
	case I_MUL:
		return in->rd == 15 || (in->accumulate && in->rn == 15) || (in->setFlags && in->cond != COND_AL);
	case I_MEM:
		return (in->writeback && in->rn == 15) || in->signExtend || in->size == 2;
	case I_BLOCK:
		return in->userBank || !in->list || in->rn == 15 || storesMovedBase(in);
	case I_B:
		return (in->target & 3) || codeKindOf(in->target) == CODE_NONE;
	case I_MRS:
		return in->rd == 15;
	default:
		return false;
	}
}

int jitLate(const struct Inst* in) {
	if (in->cond == 0xF) {
		return 0;
	}
	switch (in->kind) {
	case I_ALU:
		return !in->op2.isImm && in->op2.byReg && in->rd != 15 ? LATE_IDLE : 0;
	case I_MUL:
		return LATE_IDLE;
	case I_MEM:
		return !in->load ? LATE_ACCESS : in->rd == 15 ? 0 : LATE_IDLE;
	case I_BLOCK:
		return !in->load ? LATE_ACCESS : in->list & 0x8000 ? 0 : LATE_IDLE;
	default:
		return 0;
	}
}

// Where compiled code goes on after the exact CPU went somewhere: into the block there, or out
static void* goOn(struct Tdo* t) {
	struct Jit* jit = t->jit;
	struct TdoCpu* const cpu = &t->cpu;
	uint32_t const pc = cpu->r[15] - 4;
	struct LookupEntry const* const entry = &jit->lookup[lookupHash(pc)];
	if (entry->key != pc || cpu->time >= t->deadline || !compiledMayRun(t, pc)) {
		return jit->exitExact;
	}
	int const extra = late(cpu);
	if (extra && cpu->time + extra + entry->ahead >= t->deadline) {
		return jit->exitExact;
	}
	cpu->time += extra;
	cpu->fetchSeq = true;
	cpu->idle = false;
	return entry->entry;
}

// Runs the instruction compiled code called out for on the exact CPU, its fetch already counted. If nothing came of it
// that matters, the block goes on after it.
void* jitHelperSlow(struct Tdo* t, uint8_t* ret) {
	struct Jit* jit = t->jit;
	struct TdoCpu* const cpu = &t->cpu;
	struct SiteCacheEntry const at = *findSite(jit, ret);
	uint32_t const pc = at.site.pc;
	++jit->slowCalls;
	cpu->r[15] = pc + 8;
	cpu->prefetch[0] = t->ram[(pc >> 2) + 1];
	cpu->prefetch[1] = cpuCode(t, pc + 8);
	cpu->fetchSeq = true;
	cpu->idle = false;
	cpu->irqMasked = cpu->cpsr & PSR_I;
	cpu->fiqMasked = cpu->cpsr & PSR_F;
	cpuExecute(t, pc);
	if (at.site.resume != NO_RESUME && cpu->r[15] == pc + 8 && at.block->valid && cpu->time + at.site.remaining < t->deadline &&
			compiledMayRun(t, pc + 4)) {
		return at.block->entry + (int32_t) at.site.resume;
	}
	return at.site.resume == NO_RESUME ? goOn(t) : jit->exitExact;
}

// A jump to somewhere compiled code doesn't refill the pipeline from itself
void* jitHelperReload(struct Tdo* t, uint32_t target, uint32_t idle) {
	struct TdoCpu* const cpu = &t->cpu;
	cpu->idle = idle;
	cpu->r[15] = target;
	cpuReload(t);
	return goOn(t);
}

static void printStats(const struct Jit* jit) {
	fprintf(stderr, "jit: %llu compiled (%llu careful), %llu flushes, %llu slots reclaimed, %llu KiB of code at most; %llu invalidating writes, %llu others, %llu revived, %llu form misses\n",
		(unsigned long long) jit->compiled, (unsigned long long) jit->carefulCompiles, (unsigned long long) jit->flushes, (unsigned long long) jit->reclaims,
		(unsigned long long) jit->peakLiveBytes >> 10, (unsigned long long) jit->invalidations, (unsigned long long) jit->patchWrites,
		(unsigned long long) jit->revived, (unsigned long long) jit->formMisses);
	fprintf(stderr, "jit: exits %llu check, %llu lookup, %llu link, %llu exact; %llu instructions stepped, %llu run for compiled code; %llu idle skips\n",
		(unsigned long long) jit->exits[0], (unsigned long long) jit->exits[1], (unsigned long long) jit->exits[2], (unsigned long long) jit->exits[3],
		(unsigned long long) jit->stepped, (unsigned long long) jit->slowCalls, (unsigned long long) jit->idleSkips);
}

void jitDeinit(struct Tdo* t) {
#ifdef TDO_DSP_JIT
	dspJitDeinit(t);
#endif
	struct Jit* jit = t->jit;
	if (!jit) {
		return;
	}
	if (debug.stats) {
		printStats(jit);
	}
	freeAll(jit);
	free(jit->pages[CODE_RAM]);
	free(jit->lookup);
	free(jit->marks);
	for (int i = 0; jit->slots && i < jit->slotCount; ++i) {
		free(jit->slots[i].hot);
		free(jit->slots[i].cold);
	}
	free(jit->slots);
	free(jit->evicted);
	free(jit->evictPages);
	if (jit->code) {
		munmap(jit->code, jit->codeSize);
	}
	free(jit);
	t->jit = NULL;
	memset(t->ramCode, 0, sizeof(t->ramCode));
}

// The code memory, or NULL
static uint8_t* mapCode(size_t size, bool executable) {
	void* const code = mmap(NULL, size, PROT_READ | PROT_WRITE | (executable ? PROT_EXEC : 0), executable ? CODEMEM_FLAGS : MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return code == MAP_FAILED ? NULL : code;
}

// Maps the code memory and has the backend emit its shared routines
static void jitInit(struct Tdo* t, enum TdoCore core) {
	readDebugSettings();
	struct Jit* jit = calloc(1, sizeof(*jit));
	if (!jit) {
		return;
	}
	jit->t = t;
	t->jit = jit;
	jit->codeSize = codeSizeFor();
	if (debug.codeMb >= 4 && (size_t) debug.codeMb << 20 < jit->codeSize) {
		jit->codeSize = (size_t) debug.codeMb << 20;
	}
	jit->core = core;
	jit->backend = &jitOpsBackend;
	jit->codeAlign = 4;
#ifndef TDO_NO_NATIVE
	if (core == CORE_RECOMPILER && (jit->code = mapCode(jit->codeSize, true))) {
		jit->backend = &jitNativeBackend;
		jit->codeAlign = 2;
	}
#endif
	if (!jit->code) {
		jit->code = mapCode(jit->codeSize, false);
	}
	jit->codeEnd = jit->code + jit->codeSize;
	jit->markCap = (int) (jit->codeSize >> 20) * MARKS_PER_MIB;
	jit->marks = calloc((size_t) jit->markCap, sizeof(*jit->marks));
	jit->lookup = calloc(LOOKUP_SIZE, sizeof(*jit->lookup));
	jit->pageCount[CODE_RAM] = TDO_RAM_SIZE >> PAGE_SHIFT;
	jit->pages[CODE_RAM] = calloc(jit->pageCount[CODE_RAM], sizeof(struct PageNode*));
	jit->codeNext = jit->code;
	jit->fiqReturn = 1;
	bool ok = jit->code && jit->marks && jit->lookup && jit->pages[CODE_RAM];
	if (ok) {
		WRITE_CODE(jit, ok = jit->backend->init(jit));
	}
	if (!ok) {
		jitDeinit(t);
		return;
	}
	t->host.lookup = jit->lookup;
	jit->codeStart = jit->codeNext;
	jit->slotCount = (int) ((size_t) (jit->codeEnd - jit->codeStart) / JIT_SLOT);
	jit->slots = calloc((size_t) jit->slotCount, sizeof(*jit->slots));
	if (!jit->slots) {
		jitDeinit(t);
		return;
	}
	jitFlush(t);
	jit->flushes = 0;
#ifdef TDO_DSP_JIT
	dspJitInit(t, jit->backend != &jitOpsBackend);
#endif
}

void jitSetCore(struct Tdo* t, enum TdoCore core) {
	if ((t->jit ? t->jit->core : CORE_INTERPRETER) == core) {
		return;
	}
	jitDeinit(t);
	if (core != CORE_INTERPRETER) {
		jitInit(t, core);
	}
}
