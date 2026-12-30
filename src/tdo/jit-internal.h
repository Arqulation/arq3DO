/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TDO_JIT_INTERNAL_H
#define TDO_JIT_INTERNAL_H

// The recompiler's own structures (blocks, links, code maps, idle loops) and what jit.c and the backends share.
//
// How time is kept. An instruction's costs in RAM are all known when it is compiled. Events run only between
// instructions: the CPU goes on while its time is before t->deadline. After an access to memory or an internal cycle
// the next fetch takes longer; the exact CPU adds that ("late") as the next instruction starts, so after it has looked
// at the deadline. Compiled code adds it at once, and takes it off again wherever it leaves.

#include "arm.h"
#include "jit.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum {
	MAX_BLOCK_INSTS = 64,
	// The code memory's stretches come from it in slots of this size (jit-layout.h's STRETCH)
	JIT_SLOT = 1 << 20,
	LOOKUP_BITS = 16,
	LOOKUP_SIZE = 1 << LOOKUP_BITS,
	CODE_SIZE = 32 << 20,
	CODE_SIZE_MIN = 16 << 20,
	MARKS_PER_MIB = 8,
	BLOCK_HASH_SIZE = 1 << 16,
	SITE_CACHE_SIZE = 1024,
};

// What things cost, in ticks (cpu.c): a fetch in sequence, the first word of an access, the next ones, an internal
// cycle, and what a fetch costs more after an access or an internal cycle
enum { FETCH = 2, FIRST = 5, NEXT = 2, IDLE = 2, LATE_ACCESS = 3, LATE_IDLE = 1 };

// How the compiled code covering a word of RAM depends on it
enum {
	CODE_MAP_BAKED = 1,
	CODE_MAP_PATCHABLE = 2,
	CODE_MAP_TAIL = 3,
	// Compiled to check the word when it runs
	CODE_MAP_CHECKED = 4,
};

// How a kilobyte of RAM handles words the game rewrites: compiled for each of their forms, until one of them goes
// through more forms than its FormSet keeps; from then on (plain) as they stand.
struct PagePolicy {
	bool plain;
	// A word here dropped a form: the page turns plain when the run loop next starts
	bool dropped;
};

enum { POLICY_PAGES = TDO_RAM_SIZE >> 10 };

enum {
	MAX_FORMS = 4,
	FORM_SET_BITS = 11,
	FORM_SETS = 1 << FORM_SET_BITS,
};

// A word the game keeps rewriting, compiled to run whichever of the forms seen there it currently holds
struct Poly {
	int count;
	struct Inst forms[MAX_FORMS];
	// The bits that tell the forms apart; a field read when it runs doesn't count
	uint32_t masks[MAX_FORMS];
};

// The forms seen at a word the game keeps rewriting, most recent first
struct FormSet {
	uint32_t word;                // its index in smcWord plus one; 0 when the slot is free
	uint32_t ops[MAX_FORMS];
	uint8_t count;
	uint8_t dropped;              // forms that had to make room for another
};

enum ExitReason {
	// An instruction boundary where something may be due before the next one ends: the exact CPU goes on to it
	EXIT_CHECK,
	// The block to go on at isn't in the lookup table
	EXIT_LOOKUP,
	// A direct branch that isn't linked yet
	EXIT_LINK,
	// The exact CPU ran an instruction and left the state as it is
	EXIT_EXACT,
	EXITS,
};

static inline uint32_t lookupHash(uint32_t pc) { return (pc >> 2 ^ pc >> 14) & (LOOKUP_SIZE - 1); }

struct LookupEntry {
	uint32_t key;
	int32_t ahead;                // the block's (see there)
	void* entry;
};

struct Block;

struct Link {
	uint8_t* site;
	uint8_t* stub;
	uint32_t targetKey;
	// A rewritten word holds a form its block wasn't compiled for
	bool formMiss;
	// Leaves a block's check for its careful copy, at an instruction index
	bool careful;
	int index;
	struct Block* from;
	struct Block* to;
	struct Link* nextIncoming;
};

struct PageNode {
	struct Block* block;
	struct PageNode* next;
};

// The memories code is compiled from
enum CodeKind { CODE_NONE, CODE_RAM, CODE_KINDS };

// Where compiled code calls out for an instruction the exact CPU has to run, found from the return address
struct Site {
	uint32_t offset;              // from the block's entry to the return address
	uint32_t pc;                  // the instruction
	uint32_t resume;              // from the entry to where the block goes on after it, or NO_RESUME
	int32_t remaining;            // what the instructions up to the next check cost at most
};
#define NO_RESUME 0xFFFFFFFFu

struct SiteCacheEntry {
	const uint8_t* ret;
	struct Block* block;
	struct Site site;
};

// A compiled run of instructions, entered at its first
struct Block {
	// The idle span (see jit.c) this block lies in, plus one, or 0; worked out again when the spans change
	uint8_t idleSpan;
	// Times something was due inside it before it had a careful copy, counted from the frame in firesFrom
	uint8_t checkFires;
	uint32_t firesFrom;
	uint32_t idleSpanGen;
	uint32_t pc;
	uint32_t end;
	// In the dispatcher's direct-mapped table
	bool cached;
	// Cleared once the code it was compiled from has changed; then nothing links or dispatches to it
	bool valid;
	// A careful copy, which looks at the time before each instruction. Entries are where each one's code starts.
	bool careful;
	struct Block* twin;           // a block's careful copy
	struct Block* parent;         // a careful copy's block, for as long as that keeps it
	uint8_t** entries;
	int count;
	// What its instructions up to its second check cost at most
	int32_t ahead;
	// One bit per instruction: compiled to read its operand from memory as it runs
	uint64_t patchable;
	// Compiled for each form its word has had
	uint64_t polymorphic;
	int codeKind;
	uint32_t start, bodyStop, stop;  // in RAM: its first word, the end of its instructions and of what it prefetched
	uint8_t* entry;
	uint8_t* cold;                // where its cold code starts
	struct Link* incoming;
	struct Link* out;
	int outCount;
	struct Site* sites;
	int siteCount, siteCap;
	struct Block* hashNext;
	struct Block* allNext;
	struct Block* allPrev;
	uint8_t* bytes;               // its code, so it can come back when that is copied in again
	struct Block* dormantNext;
	bool idleHead;                // compiled as an idle loop's head
	uint32_t codeBytes;
	bool evicting;                // going away with a slot of the code memory being reclaimed
};

enum {
	IDLE_PROBE_STEPS = 128,
	IDLE_SPANS = 64,
	IDLE_HEADS = 8,
	// Something due in a loop this many times in a frame makes its head an idle head; a head where this many probes
	// skipped nothing stops being one
	IDLE_NOMINATE = 16,
	IDLE_GIVE_UP = 64,
	IDLE_SPAN_BYTES = 1024,
};

struct JitBackend;

struct Jit {
	struct Tdo* t;
	const struct JitBackend* backend;
	enum TdoCore core;            // what was asked for
	int codeAlign;                // what the places in its code are multiples of, as a shift
	// Loops compiled code may go round: from a block ending in a branch back to an earlier one (the head) through that
	// branch, with how many times something was due in one of their blocks
	struct { uint32_t head, end, hits, frame; } idleSpans[IDLE_SPANS];
	int idleSpanNext;
	uint32_t idleSpanGen;
	struct { uint32_t key, probes, skips; } idleHeads[IDLE_HEADS];
	uint32_t idleRejected[IDLE_HEADS];
	int idleRejectedNext;

	// The code memory in slots of JIT_SLOT bytes from codeStart: the unit a full code memory reclaims
	struct CodeSlot {
		struct Block** hot;
		size_t hotCount, hotCap;
		struct Block** cold;
		size_t coldCount, coldCap;
		uint64_t live;
	}* slots;
	int slotCount;
	int currentSlot;
	const struct Block* pinned;
	struct Block** evicted;
	int evictedCount, evictedCap;
	uint32_t* evictPages;
	int evictPageCount, evictPageCap;
	uint64_t codeEpoch;
	uint64_t liveBytes, peakLiveBytes;
	struct SiteCacheEntry siteCache[SITE_CACHE_SIZE];
	struct FormSet formSets[FORM_SETS];
	uint8_t* code;
	uint8_t* codeEnd;
	size_t codeSize;
	uint8_t* codeStart;
	uint8_t* codeNext;
	uint8_t* hotEnd;
	uint8_t* coldNext;
	uint8_t* coldEnd;
	struct LookupEntry* lookup;
	struct Block* hash[BLOCK_HASH_SIZE];
	struct Block* dormant[BLOCK_HASH_SIZE];
	struct Block* allBlocks;
	struct PageNode** pages[CODE_KINDS];
	uint32_t pageCount[CODE_KINDS];

	uint32_t frame;
	uint32_t fiqReturn;           // where the CPU comes back to from the FIQ it took last; 1: nowhere
	// The straight line being stepped through: a block met for the first time, or the rest of one
	uint32_t coldPc;
	int coldLeft;
	uint8_t seenCount[LOOKUP_SIZE];

	// Shared routines
	int (*enter)(struct Tdo*, void* entry);
	uint8_t* exitRoutine;
	uint8_t* exitExact;
	uint8_t* exitLinkRoutine;
	uint8_t* spillRoutine;
	uint8_t* reloadRoutine;
	uint8_t* slowRoutine;
	uint8_t* dispatch[2];         // a jump to w0, and one after an internal cycle
	uint8_t* lookupMiss;
	uint8_t* shiftRoutines[4];
	uint8_t* memRoutines[4];

	// For each word of RAM: what was last compiled there, how many times it was rewritten, how many of those changed
	// more than a patchable field, and the frame of the last of them
	uint32_t smcWord[TDO_RAM_SIZE / 4];
	uint8_t smcCount[TDO_RAM_SIZE / 4];
	uint8_t smcShapes[TDO_RAM_SIZE / 4];
	uint16_t smcShapeFrame[TDO_RAM_SIZE / 4];
	struct PagePolicy policy[POLICY_PAGES];
	bool policyDue;

	uint64_t hotBytes, coldBytes, wastedBytes;
	uint64_t carefulCompiles, carefulBytes, carefulAtFlush;
	uint8_t* hotMark;
	uint8_t* coldMark;
	struct StretchMark { uint8_t* start; uint8_t* hotEnd; }* marks;
	int markCount, markCap;
	uint8_t* freshNext;
	// For ARQ_3DO_STATS
	uint64_t compiled, flushes, reclaims, invalidations, revived, stepped, slowCalls, patchWrites, formMisses, idleSkips;
	uint64_t exits[EXITS];
};

enum MemKind { MEM_LOAD32, MEM_LOAD8, MEM_STORE32, MEM_STORE8 };

int codeKindOf(uint32_t address);
bool jitIsIdleHead(const struct Jit*, uint32_t pc);
struct Site* jitRecordSite(struct Block*, uint32_t offset, uint32_t pc);
// With ARQ_3DO_PERFMAP set, names generated code for perf in /tmp/perf-<pid>.map
void jitNameCode(const void* start, const void* end, const char* name);
void jitNameBlock(const struct Block*, const void* bodyEnd, const void* cold, const void* end);
uint8_t* jitReclaimSlot(struct Jit*);
// Instructions the exact CPU runs
bool jitStepOnly(const struct Inst*);
// What it makes the next fetch cost more, when it runs
int jitLate(const struct Inst*);
// What it costs at most
int jitCost(const struct Inst*);

// Called from compiled code, with the state in memory: each returns the host address to go on at
void* jitHelperSlow(struct Tdo*, uint8_t* ret);
void* jitHelperReload(struct Tdo*, uint32_t target, uint32_t idle);

// An STM with writeback whose base isn't the first register in the list stores the base already moved
static inline bool storesMovedBase(const struct Inst* in) {
	return !in->load && in->writeback && (in->list & (1 << in->rn)) && (in->list & ((1 << in->rn) - 1));
}

// What makes blocks into something the host can run: its own code (a64/, a32/ or x64/), or operations that a function
// in C runs (ops/), which any host has
struct JitBackend {
	bool (*init)(struct Jit*);
	bool (*compile)(struct Jit*, struct Block*, struct Inst* insts, int count);
	void (*patchJump)(uint8_t* site, const void* target);
	void (*reset)(struct Jit*);
	bool (*coldSide)(const struct Jit*, const uint8_t* p);
};
#ifndef TDO_NO_NATIVE
extern const struct JitBackend jitNativeBackend;
#endif
extern const struct JitBackend jitOpsBackend;

// cpu.c
void cpuDecode(struct Inst* in, uint32_t address, uint32_t opcode);
bool cpuEndsBlock(const struct Inst* in);
void cpuStep(struct Tdo* t);
void cpuExecute(struct Tdo* t, uint32_t address);
void cpuReload(struct Tdo* t);
void cpuRestart(struct Tdo* t);     // if a reset was asked for
uint32_t cpuCode(struct Tdo* t, uint32_t address);

#endif
