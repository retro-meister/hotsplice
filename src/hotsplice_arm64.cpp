// arm64 machine code: sending a function's callers to a new version, and re-aiming the instruction pairs
// that compute an address.

static const u32 ARM64_NOP = 0xd503201f;
static const u32 ARM64_BRANCH_BACK_16 = 0x17fffffc; // b .-16
static const u32 ARM64_LOAD_X16 = 0x58000050;       // ldr x16, .+8
static const u32 ARM64_BRANCH_X16 = 0xd61f0200;     // br x16

// A function built with -fpatchable-function-entry=5,4 starts with one no-op and has four more just before it.
// Redirecting it fills the four with "load the 8-byte target that follows and jump to it", then turns the first
// no-op into a jump back into them. Both writes replace no-ops, which the architecture allows while other threads
// run the code. `pads` must be written before `entries`.
static bool arch_redirect(u64 entry, u64 target, Array<Code_Write> *pads, Array<Code_Write> *entries)
{
    const u32 *code = (const u32 *)entry;
    bool entry_ready = code[0] == ARM64_NOP || code[0] == ARM64_BRANCH_BACK_16;
    bool pad_empty = code[-4] == ARM64_NOP && code[-3] == ARM64_NOP && code[-2] == ARM64_NOP && code[-1] == ARM64_NOP;
    bool pad_used = code[-4] == ARM64_LOAD_X16 && code[-3] == ARM64_BRANCH_X16;
    if (entry_ready && (pad_empty || pad_used))
    {
        Code_Write pad = {entry - 16, 16, {}};
        u32 words[2] = {ARM64_LOAD_X16, ARM64_BRANCH_X16};
        memcpy(pad.bytes, words, 8);
        memcpy(pad.bytes + 8, &target, 8);
        array_push(pads, pad);
        Code_Write jump = {entry, 4, {}};
        memcpy(jump.bytes, &ARM64_BRANCH_BACK_16, 4);
        array_push(entries, jump);
        return true;
    }
    // No padding: the function was built without hotsplice's flags. A plain branch still works when the new version
    // is within reach, at the cost of overwriting the first instruction.
    i64 distance = (i64)target - (i64)entry;
    if (distance >= -(1ll << 27) && distance < (1ll << 27))
    {
        u32 branch = 0x14000000u | ((u32)(distance >> 2) & 0x03ffffffu);
        Code_Write jump = {entry, 4, {}};
        memcpy(jump.bytes, &branch, 4);
        array_push(entries, jump);
        return true;
    }
    return false;
}

static bool arm64_is_adrp(u32 instruction)
{
    return (instruction & 0x9f000000u) == 0x90000000u;
}

// The page an ADRP at `site` points to.
static u64 arm64_adrp_page(u64 site, u32 instruction)
{
    i64 pages = (i64)(((instruction >> 29) & 3) | (((instruction >> 5) & 0x7ffff) << 2));
    pages = (pages << 43) >> 43;
    return (site & ~0xfffull) + (u64)(pages << 12);
}

// Re-aims an ADRP at the page of `target`. Fails if it is more than 4 GB away.
static bool arm64_set_adrp(u64 site, u32 *instruction, u64 target)
{
    i64 pages = ((i64)(target & ~0xfffull) - (i64)(site & ~0xfffull)) >> 12;
    if (pages < -(1ll << 20) || pages >= (1ll << 20))
        return false;
    *instruction = (*instruction & 0x9f00001fu) | (((u32)pages & 3) << 29) | ((((u32)(pages >> 2)) & 0x7ffff) << 5);
    return true;
}

static bool arm64_is_add_immediate(u32 instruction)
{
    return (instruction & 0x1f800000u) == 0x11000000u;
}

// A load or store with an unsigned offset: ldr x8, [x8, #offset] and friends.
static bool arm64_is_load_store(u32 instruction)
{
    return (instruction & 0x3b000000u) == 0x39000000u;
}

static u32 arm64_load_store_scale(u32 instruction)
{
    u32 scale = instruction >> 30;
    bool vector = instruction & (1u << 26);
    if (vector && scale == 0 && (instruction & (1u << 23)))
        scale = 4; // 128-bit register
    return scale;
}

// Sets the low 12 bits of an address in the instruction that follows an ADRP.
static bool arm64_set_page_offset(u32 *instruction, u64 target)
{
    u32 offset = (u32)(target & 0xfff);
    if (arm64_is_add_immediate(*instruction))
    {
        if (*instruction & (1u << 22))
            return false;
        *instruction = (*instruction & ~(0xfffu << 10)) | (offset << 10);
        return true;
    }
    if (arm64_is_load_store(*instruction))
    {
        u32 scale = arm64_load_store_scale(*instruction);
        if (offset & ((1u << scale) - 1))
            return false;
        *instruction = (*instruction & ~(0xfffu << 10)) | ((offset >> scale) << 10);
        return true;
    }
    return false;
}

// The byte offset a load or store adds to its base register.
static u64 arm64_load_store_offset(u32 instruction)
{
    return (u64)((instruction >> 10) & 0xfff) << arm64_load_store_scale(instruction);
}

// --- Used by crash recovery ---

// After a breakpoint instruction traps, the reported address is the instruction itself (on x64 it is the next one).
static const bool ARCH_TRAP_REPORTS_NEXT_INSTRUCTION = false;

static u32 arch_instruction_length(const u8 *instruction)
{
    (void)instruction;
    return 4;
}

static void arch_fill_no_ops(u8 *bytes, u32 size)
{
    for (u32 i = 0; i + 4 <= size; i += 4)
        memcpy(bytes + i, &ARM64_NOP, 4);
}
