// x64 machine code: sending a function's callers to a new version, re-aiming a 32-bit relative address,
// and measuring instructions for crash recovery.

// A reloadable function has 14 unused bytes before it and starts with something at least 2 bytes long:
//   gcc and clang:  -fpatchable-function-entry=16,14 puts 14 no-op bytes before and a 2-byte no-op at the start.
//   MSVC:           /FUNCTIONPADMIN:16 leaves the bytes before, and x64 functions always start with an instruction
//                   of 2 bytes or more.
// Redirecting writes "jump to the 8-byte address that follows" into the 14 bytes, then replaces the first 2 bytes
// with a short jump back into them. `pads` must be written before `entries`.
static bool x64_is_padding(const u8 *bytes, u32 count)
{
    // No-ops come in many lengths; all of them are built from these bytes. 0xcc is the linker's filler.
    for (u32 i = 0; i < count; i++)
    {
        u8 b = bytes[i];
        if (b != 0x90 && b != 0xcc && b != 0x66 && b != 0x0f && b != 0x1f && b != 0x00 && b != 0x40 && b != 0x44 && b != 0x80 && b != 0x84 &&
            b != 0x2e)
            return false;
    }
    return true;
}

static bool arch_redirect(u64 entry, u64 target, Array<Code_Write> *pads, Array<Code_Write> *entries)
{
    const u8 *code = (const u8 *)entry;
    bool pad_used = code[-14] == 0xff && code[-13] == 0x25 && memcmp(code - 12, "\0\0\0\0", 4) == 0;
    bool entry_used = code[0] == 0xeb && code[1] == 0xf0;
    if (pad_used && entry_used)
    {
        // Already redirected: only the address changes. As a single 8-byte write it cannot be seen half-done by a
        // thread that is taking the jump, unless it happens to straddle two cache lines.
        Code_Write address = {entry - 8, 8, {}};
        memcpy(address.bytes, &target, 8);
        array_push(pads, address);
        return true;
    }
    if (x64_is_padding(code - 14, 14))
    {
        Code_Write pad = {entry - 14, 14, {0xff, 0x25, 0, 0, 0, 0}};
        memcpy(pad.bytes + 6, &target, 8);
        array_push(pads, pad);
        Code_Write jump = {entry, 2, {0xeb, 0xf0}};
        array_push(entries, jump);
        return true;
    }
    // No padding: the function was built without Splice's flags. A 5-byte jump over its first instructions still
    // works when the new version is within 2 GB.
    i64 distance = (i64)target - (i64)(entry + 5);
    if (distance >= INT32_MIN && distance <= INT32_MAX)
    {
        Code_Write jump = {entry, 5, {0xe9}};
        i32 relative = (i32)distance;
        memcpy(jump.bytes + 1, &relative, 4);
        array_push(entries, jump);
        return true;
    }
    return false;
}

// Makes a 32-bit relative field at `site` refer to `target`. `addend` is what the object file's relocation adds
// (usually -4, because the processor counts from the end of the field). Fails if the target is over 2 GB away.
static bool x64_set_relative(u64 site, i64 addend, u64 target, Array<Code_Write> *code)
{
    i64 value = (i64)target + addend - (i64)site;
    if (value < INT32_MIN || value > INT32_MAX)
        return false;
    Code_Write write = {site, 4, {}};
    i32 relative = (i32)value;
    memcpy(write.bytes, &relative, 4);
    array_push(code, write);
    return true;
}

// --- Used by crash recovery ---

// After a breakpoint instruction traps, the reported address is the one after it.
static const bool ARCH_TRAP_REPORTS_NEXT_INSTRUCTION = true;

static void arch_fill_no_ops(u8 *bytes, u32 size)
{
    memset(bytes, 0x90, size);
}

// The length in bytes of the instruction at `code`. Covers the instructions compilers emit; returns 0 when unsure.
static u32 arch_instruction_length(const u8 *code)
{
    const u8 *p = code;
    bool operand16 = false, address32 = false, rex_w = false;
    for (;; p++)
    {
        if (*p == 0x66)
            operand16 = true;
        else if (*p == 0x67)
            address32 = true;
        else if (*p != 0xf0 && *p != 0xf2 && *p != 0xf3 && *p != 0x2e && *p != 0x36 && *p != 0x3e && *p != 0x26 && *p != 0x64 && *p != 0x65)
            break;
    }
    // Which opcode table: 0 is one-byte opcodes, 1 is 0F xx, 2 is 0F 38 xx, 3 is 0F 3A xx.
    int map = 0;
    u8 opcode;
    if (*p == 0xc5)
    {
        map = 1;
        opcode = p[2];
        p += 3;
    }
    else if (*p == 0xc4)
    {
        map = p[1] & 0x1f;
        opcode = p[3];
        p += 4;
    }
    else if (*p == 0x62)
    {
        map = p[1] & 7;
        opcode = p[4];
        p += 5;
    }
    else
    {
        if ((*p & 0xf0) == 0x40)
            rex_w = *p++ & 8;
        opcode = *p++;
        if (opcode == 0x0f)
        {
            opcode = *p++;
            map = 1;
            if (opcode == 0x38 || opcode == 0x3a)
            {
                map = opcode == 0x38 ? 2 : 3;
                opcode = *p++;
            }
        }
    }
    if (map < 0 || map > 3)
        return 0;

    bool has_modrm = false;
    u32 immediate = 0;
    u32 wide = operand16 ? 2 : 4; // Size of a "32-bit" immediate under the operand-size prefix.
    if (map == 0)
    {
        u8 low = opcode & 7, high = opcode >> 3;
        if (opcode < 0x40)
        {
            has_modrm = low < 4;
            immediate = low == 4 ? 1 : low == 5 ? wide : 0;
        }
        else if (opcode == 0x63 || (opcode >= 0x84 && opcode <= 0x8f) || (opcode >= 0xd0 && opcode <= 0xdf) || opcode == 0xfe || opcode == 0xff)
            has_modrm = true;
        else if (opcode == 0x69 || opcode == 0x81 || opcode == 0xc7)
        {
            has_modrm = true;
            immediate = wide;
        }
        else if (opcode == 0x6b || opcode == 0x80 || opcode == 0x83 || opcode == 0xc0 || opcode == 0xc1 || opcode == 0xc6)
        {
            has_modrm = true;
            immediate = 1;
        }
        else if (opcode == 0xf6 || opcode == 0xf7)
        {
            has_modrm = true;
            if (((p[0] >> 3) & 7) < 2)
                immediate = opcode == 0xf6 ? 1 : wide;
        }
        else if (opcode == 0x68 || opcode == 0xa9 || opcode == 0xe8 || opcode == 0xe9)
            immediate = opcode >= 0xe8 ? 4 : wide;
        else if (opcode == 0x6a || (opcode >= 0x70 && opcode <= 0x7f) || opcode == 0xa8 || high == 0x16 || opcode == 0xcd ||
                 (opcode >= 0xe0 && opcode <= 0xe7) || opcode == 0xeb)
            immediate = 1;
        else if (high == 0x17)
            immediate = rex_w ? 8 : wide;
        else if (opcode >= 0xa0 && opcode <= 0xa3)
            immediate = address32 ? 4 : 8;
        else if (opcode == 0xc2)
            immediate = 2;
        else if (opcode == 0xc8)
            immediate = 3;
    }
    else if (map == 1)
    {
        bool no_modrm = opcode == 0x05 || opcode == 0x0b || opcode == 0x31 || opcode == 0xa2 || opcode == 0x77 || (opcode >= 0xc8 && opcode <= 0xcf) ||
                        opcode == 0xa0 || opcode == 0xa1 || opcode == 0xa8 || opcode == 0xa9 || (opcode >= 0x30 && opcode <= 0x37) ||
                        (opcode >= 0x06 && opcode <= 0x09);
        if (opcode >= 0x80 && opcode <= 0x8f)
            immediate = 4;
        else
            has_modrm = !no_modrm;
        if ((opcode >= 0x70 && opcode <= 0x73) || opcode == 0xa4 || opcode == 0xac || opcode == 0xba || opcode == 0xc2 ||
            (opcode >= 0xc4 && opcode <= 0xc6))
            immediate = 1;
    }
    else
    {
        has_modrm = true;
        immediate = map == 3 ? 1 : 0;
    }

    if (has_modrm)
    {
        u8 modrm = *p++;
        u8 mode = modrm >> 6, rm = modrm & 7;
        if (mode != 3)
        {
            bool base_is_displacement = false;
            if (rm == 4)
                base_is_displacement = (*p++ & 7) == 5;
            if (mode == 1)
                p += 1;
            else if (mode == 2 || (mode == 0 && (rm == 5 || base_is_displacement)))
                p += 4;
        }
    }
    p += immediate;
    return (u32)(p - code);
}
