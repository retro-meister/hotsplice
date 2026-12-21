// Linux: reading symbols from ELF files, linking a patch next to the program, and making a loaded patch use the
// running program's functions and variables.
//
// A patch is linked as a position-independent executable at an address hotsplice picks, within 2 GB of the program,
// and then loaded like a shared library. Everything the patch needs from outside is given a stand-in in a small
// generated assembly file, so the linker sees no undefined symbols:
//   - a function gets a stub that jumps to the real function, wherever it is;
//   - a variable gets a placeholder, and every reference to it is re-aimed at the real variable after loading.

#include <elf.h>
#include <link.h>

static const char *PLATFORM_LIBRARY_SUFFIX = ".so";
static const char *PLATFORM_OBJECT_SUFFIX = ".o";

struct Elf
{
    u8 *data;
    size_t size;
    const Elf64_Ehdr *header;
    const Elf64_Shdr *sections;
    const char *section_names;
    const Elf64_Sym *symbols;
    u32 symbol_count;
    const char *strings;
    u32 shared_locals; // Local symbols from this index on belong to no one file. See elf_symbol_is_file_local().
};

static bool elf_open(Elf *elf, const char *path)
{
    *elf = {};
    if (!os_read_file(path, &elf->data, &elf->size))
        return false;
    const Elf64_Ehdr *header = (const Elf64_Ehdr *)elf->data;
    if (elf->size < sizeof(*header) || memcmp(header->e_ident, ELFMAG, SELFMAG) != 0 || header->e_ident[EI_CLASS] != ELFCLASS64)
    {
        free(elf->data);
        *elf = {};
        return false;
    }
    elf->header = header;
    elf->sections = (const Elf64_Shdr *)(elf->data + header->e_shoff);
    elf->section_names = (const char *)elf->data + elf->sections[header->e_shstrndx].sh_offset;
    for (u32 i = 0; i < header->e_shnum; i++)
        if (elf->sections[i].sh_type == SHT_SYMTAB)
        {
            elf->symbols = (const Elf64_Sym *)(elf->data + elf->sections[i].sh_offset);
            elf->symbol_count = (u32)(elf->sections[i].sh_size / sizeof(Elf64_Sym));
            elf->strings = (const char *)elf->data + elf->sections[elf->sections[i].sh_link].sh_offset;
        }
    // The linker ends the per-file runs of local symbols with a file marker that has no name.
    elf->shared_locals = elf->symbol_count;
    for (u32 i = 0; i < elf->symbol_count; i++)
        if (ELF64_ST_TYPE(elf->symbols[i].st_info) == STT_FILE && !elf->strings[elf->symbols[i].st_name])
            elf->shared_locals = i;
    return true;
}

static void elf_close(Elf *elf)
{
    free(elf->data);
    *elf = {};
}

static const char *elf_section_name(const Elf *elf, u32 section)
{
    return elf->section_names + elf->sections[section].sh_name;
}

// Every section of a patch object that holds references gets a symbol with this prefix at its start. After
// linking, the symbol says where the section ended up. See platform_prepare_object().
static const char *const ELF_MARKER_PREFIX = "hotsplice.at.";

// The marker's name for one section of one object file. The path keeps names from different objects apart.
static char *elf_marker_name(const char *object_path, u32 section)
{
    return str_printf("%s%llx.%u", ELF_MARKER_PREFIX, (unsigned long long)str_hash(object_path, 0), section);
}

// Writable data that stays writable. ".data.rel.ro" is only writable while the loader fills in addresses; it
// holds things like tables of function pointers, which should come from the new code.
static bool elf_section_is_mutable(const Elf *elf, u32 section)
{
    if (section == SHN_UNDEF || section >= elf->header->e_shnum)
        return false;
    const Elf64_Shdr *header = &elf->sections[section];
    if (!(header->sh_flags & SHF_WRITE) || !(header->sh_flags & SHF_ALLOC) || (header->sh_flags & SHF_EXECINSTR))
        return false;
    if (header->sh_type != SHT_PROGBITS && header->sh_type != SHT_NOBITS)
        return false;
    return !str_starts(elf_section_name(elf, section), ".data.rel.ro");
}

// A named function or variable that is defined in this file.
static bool elf_symbol_is_usable(const Elf *elf, const Elf64_Sym *symbol)
{
    u32 type = ELF64_ST_TYPE(symbol->st_info);
    if (type != STT_FUNC && type != STT_OBJECT && type != STT_TLS && type != STT_GNU_IFUNC && type != STT_NOTYPE)
        return false;
    if (symbol->st_shndx == SHN_UNDEF || symbol->st_shndx >= elf->header->e_shnum)
        return false;
    // Only things that are loaded into memory. This leaves out the labels compilers put on section groups, which
    // the linker drops.
    if (!(elf->sections[symbol->st_shndx].sh_flags & SHF_ALLOC))
        return false;
    const char *name = elf->strings + symbol->st_name;
    return name[0] && !str_starts(name, ".L") && !str_starts(name, ELF_MARKER_PREFIX);
}

// True for a symbol only its own source file can name, such as a static function. A symbol with hidden visibility
// is not one of these: every file of the program can name it, and the linker lists it as local only because
// nothing outside the program can. Linkers show that in one of two ways: they keep the "hidden" mark, or they move
// the symbol to a run of locals at the end that belongs to no file.
static bool elf_symbol_is_file_local(const Elf *elf, const Elf64_Sym *symbol)
{
    if (ELF64_ST_BIND(symbol->st_info) != STB_LOCAL)
        return false;
    u32 visibility = ELF64_ST_VISIBILITY(symbol->st_other);
    if (visibility == STV_HIDDEN || visibility == STV_INTERNAL)
        return false;
    return (u32)(symbol - elf->symbols) < elf->shared_locals;
}

static Symbol_Kind elf_symbol_kind(const Elf *elf, const Elf64_Sym *symbol)
{
    u32 type = ELF64_ST_TYPE(symbol->st_info);
    if (type == STT_FUNC || type == STT_GNU_IFUNC || (elf->sections[symbol->st_shndx].sh_flags & SHF_EXECINSTR))
        return SYMBOL_FUNCTION;
    return elf_section_is_mutable(elf, symbol->st_shndx) ? SYMBOL_MUTABLE : SYMBOL_CONST;
}

// The linker keeps each input file's local symbols together, after a marker symbol carrying the file's name.
// A "group" is one such run. It is how two `static int count` in different files are told apart.
struct Elf_Groups
{
    Array<const char *> files; // The marker's name for each group, usually just "name.c" without a folder.
    i32 *group_of;             // For every symbol: its group, or -1.
    Symbol_Table locals;       // (group, name) to symbol index.
};

static void elf_read_groups(const Elf *elf, Elf_Groups *groups)
{
    *groups = {};
    groups->group_of = (i32 *)mem_alloc(sizeof(i32) * (elf->symbol_count + 1));
    i32 group = -1;
    for (u32 i = 0; i < elf->symbol_count; i++)
    {
        const Elf64_Sym *symbol = &elf->symbols[i];
        groups->group_of[i] = -1;
        if (ELF64_ST_TYPE(symbol->st_info) == STT_FILE)
        {
            const char *name = elf->strings + symbol->st_name;
            group = -1;
            if (name[0])
            {
                group = (i32)groups->files.count;
                array_push(&groups->files, name);
            }
            continue;
        }
        if (!elf_symbol_is_file_local(elf, symbol) || group < 0 || !elf_symbol_is_usable(elf, symbol))
            continue;
        groups->group_of[i] = group;
        symbol_add(&groups->locals, group, elf->strings + symbol->st_name, SYMBOL_CONST, i);
    }
}

static void elf_free_groups(Elf_Groups *groups)
{
    array_free(&groups->files);
    free(groups->group_of);
    symbol_table_free(&groups->locals);
    *groups = {};
}

// Finds the group in a linked image that came from this object file: the one with the same file name whose local
// symbols include all of the object's. `taken` marks groups already claimed. Returns -1 if there is none, which is
// normal for an object without local symbols.
static i32 elf_match_group(const Elf *object, Elf_Groups *groups, bool *taken)
{
    const char *file = nullptr;
    u32 local_count = 0;
    for (u32 i = 0; i < object->symbol_count; i++)
    {
        const Elf64_Sym *symbol = &object->symbols[i];
        if (ELF64_ST_TYPE(symbol->st_info) == STT_FILE && !file)
            file = object->strings + symbol->st_name;
        else if (ELF64_ST_BIND(symbol->st_info) == STB_LOCAL && elf_symbol_is_usable(object, symbol))
            local_count++;
    }
    if (!file || !local_count)
        return -1;
    for (u32 g = 0; g < groups->files.count; g++)
    {
        if (taken[g] || !str_eq(groups->files[g], file))
            continue;
        u32 found = 0;
        for (u32 i = 0; i < object->symbol_count; i++)
        {
            const Elf64_Sym *symbol = &object->symbols[i];
            if (ELF64_ST_BIND(symbol->st_info) == STB_LOCAL && elf_symbol_is_usable(object, symbol))
                found += symbol_find(&groups->locals, (i32)g, object->strings + symbol->st_name) != nullptr;
        }
        if (found == local_count)
            return (i32)g;
    }
    return -1;
}

// --- The running program ---

static Elf elf_program;
static Elf_Groups elf_program_groups;
static u64 elf_program_bias;        // Added to addresses in the file to get addresses in memory.
static u64 elf_program_start;       // Lowest address the program occupies.
static u64 elf_program_tls_offset;  // A thread-local variable is at (thread pointer - this + its value in the file).

static int elf_first_module(struct dl_phdr_info *info, size_t, void *)
{
    elf_program_bias = info->dlpi_addr;
    elf_program_start = ~0ull;
    for (int i = 0; i < info->dlpi_phnum; i++)
    {
        const ElfW(Phdr) *segment = &info->dlpi_phdr[i];
        if (segment->p_type == PT_LOAD && info->dlpi_addr + segment->p_vaddr < elf_program_start)
            elf_program_start = info->dlpi_addr + segment->p_vaddr;
        if (segment->p_type == PT_TLS && segment->p_align)
        {
            // The same arithmetic the C library uses to place the program's thread-local block below the thread pointer.
            u64 first_byte = (0 - (segment->p_vaddr & (segment->p_align - 1))) & (segment->p_align - 1);
            u64 block = segment->p_memsz - first_byte + segment->p_align - 1;
            elf_program_tls_offset = block / segment->p_align * segment->p_align + first_byte;
        }
    }
    return 1;
}

// Names in a program's symbol table can carry a version, as in "stdout@GLIBC_2.2.5".
static const char *elf_plain_name(const char *name)
{
    const char *at = strchr(name, '@');
    return at ? str_copy_n(name, (size_t)(at - name)) : name;
}

// Lists the program's symbols. Units are not known yet: each file-local symbol carries its group number in `unit`
// until elf_assign_units() has matched the groups to compile commands.
static bool platform_read_program(Image *image, char *build_id, Builder *error)
{
    char *path = os_executable_path();
    if (!path || !elf_open(&elf_program, path) || !elf_program.symbols)
    {
        builder_add(error, "The program has no symbol table. Do not strip it.\n");
        return false;
    }
    dl_iterate_phdr(elf_first_module, nullptr);
    elf_read_groups(&elf_program, &elf_program_groups);

    for (u32 i = 0; i < elf_program.symbol_count; i++)
    {
        const Elf64_Sym *symbol = &elf_program.symbols[i];
        if (!elf_symbol_is_usable(&elf_program, symbol))
            continue;
        Image_Symbol *out = array_add(&image->symbols);
        out->global = !elf_symbol_is_file_local(&elf_program, symbol);
        out->name = out->global ? elf_plain_name(elf_program.strings + symbol->st_name) : elf_program.strings + symbol->st_name;
        out->kind = elf_symbol_kind(&elf_program, symbol);
        bool thread_local_symbol = ELF64_ST_TYPE(symbol->st_info) == STT_TLS;
        out->address = thread_local_symbol ? symbol->st_value - elf_program_tls_offset : symbol->st_value + elf_program_bias;
        out->unit = elf_program_groups.group_of[i];
    }

    // The build id changes whenever the program is linked again.
    memset(build_id, '0', 32);
    build_id[32] = 0;
    bool has_id = false;
    for (u32 i = 0; i < elf_program.header->e_shnum && !has_id; i++)
    {
        const Elf64_Shdr *section = &elf_program.sections[i];
        if (section->sh_type != SHT_NOTE || !str_eq(elf_section_name(&elf_program, i), ".note.gnu.build-id"))
            continue;
        const Elf64_Nhdr *note = (const Elf64_Nhdr *)(elf_program.data + section->sh_offset);
        const u8 *bytes = (const u8 *)(note + 1) + ((note->n_namesz + 3) & ~3u);
        for (u32 b = 0; b < note->n_descsz && b < 16; b++)
            snprintf(build_id + b * 2, 3, "%02x", bytes[b]);
        has_id = true;
    }
    if (!has_id)
        snprintf(build_id, 33, "%016llx%016llx", (unsigned long long)os_file_time(path), (unsigned long long)elf_program.size);
    free(path);
    return true;
}

// Works out which compile command produced which part of the program, by matching each command's object file
// against the program's symbol groups. Fills `image->units` and gives every file-local symbol its unit.
static void elf_assign_units(Image *image, Array<Command> *commands)
{
    Symbol_Table globals = {};
    for (u32 i = 0; i < image->symbols.count; i++)
        if (image->symbols[i].global)
            symbol_add(&globals, 0, image->symbols[i].name, SYMBOL_CONST, 0);
    u32 group_count = elf_program_groups.files.count;
    bool *taken = (bool *)mem_alloc(group_count + 1);
    i32 *unit_of_group = (i32 *)mem_alloc(sizeof(i32) * (group_count + 1));
    for (u32 g = 0; g < group_count; g++)
        unit_of_group[g] = -1;
    Symbol_Table seen_outputs = {};

    for (u32 c = 0; c < commands->count; c++)
    {
        const Command *command = &commands->data[c];
        if (!command->output[0] || symbol_find(&seen_outputs, 0, command->output))
            continue;
        symbol_add(&seen_outputs, 0, command->output, SYMBOL_CONST, 0);
        Elf object;
        if (!elf_open(&object, command->output))
            continue;
        if (!object.symbols)
        {
            elf_close(&object);
            continue;
        }
        i32 group = elf_match_group(&object, &elf_program_groups, taken);
        // An object without local symbols has no group; it is part of the program if the program has its globals.
        bool member = group >= 0;
        for (u32 i = 0; i < object.symbol_count && !member; i++)
        {
            const Elf64_Sym *symbol = &object.symbols[i];
            if (ELF64_ST_BIND(symbol->st_info) == STB_GLOBAL && ELF64_ST_TYPE(symbol->st_info) == STT_FUNC &&
                elf_symbol_is_usable(&object, symbol))
                member = symbol_find(&globals, 0, object.strings + symbol->st_name) != nullptr;
        }
        elf_close(&object);
        if (!member)
            continue;
        if (group >= 0)
        {
            taken[group] = true;
            unit_of_group[group] = (i32)image->units.count;
        }
        Image_Unit *unit = array_add(&image->units);
        unit->source = str_copy(command->file);
        unit->object = str_copy(command->output);
    }
    for (u32 i = 0; i < image->symbols.count; i++)
    {
        Image_Symbol *symbol = &image->symbols[i];
        if (!symbol->global && symbol->unit >= 0)
            symbol->unit = unit_of_group[symbol->unit];
    }
    free(taken);
    free(unit_of_group);
    symbol_table_free(&globals);
    symbol_table_free(&seen_outputs);
}

// --- Preparing and linking a patch ---

// Gets a new object ready to be linked into a patch, by rewriting the file:
//   - Its start-up code is switched off, so loading the patch does not construct the file's globals a second time.
//     The linker recognises that code by its section names, so those are changed.
//   - Every section that holds references to other things gets a marker symbol at its start, so that after linking
//     hotsplice knows exactly where each reference is. Compilers put some references in places no named symbol covers.
static bool platform_prepare_object(const char *path, Builder *error)
{
    Elf object;
    if (!elf_open(&object, path) || !object.symbols)
    {
        builder_printf(error, "Could not read %s\n", path);
        return false;
    }
    u32 section_count = object.header->e_shnum;
    u32 symtab_index = 0;
    bool *wants_marker = (bool *)mem_alloc(section_count + 1);
    u32 marker_count = 0;
    for (u32 i = 0; i < section_count; i++)
    {
        Elf64_Shdr *section = (Elf64_Shdr *)&object.sections[i];
        char *name = (char *)elf_section_name(&object, i);
        const char *prefixes[] = {".init_array", ".fini_array", ".preinit_array", ".ctors", ".dtors"};
        for (int p = 0; p < 5; p++)
            if (str_starts(name, prefixes[p]))
            {
                name[1] = 'x';
                section->sh_type = SHT_PROGBITS;
            }
        if (section->sh_type == SHT_SYMTAB)
            symtab_index = i;
        // A section needs a marker if another section lists references inside it. Section numbers too large for
        // a symbol's 16-bit field are left out; their references are then skipped.
        u32 target = section->sh_info;
        if (section->sh_type == SHT_RELA && target < section_count && target < SHN_LORESERVE &&
            (object.sections[target].sh_flags & SHF_ALLOC) && !wants_marker[target])
        {
            wants_marker[target] = true;
            marker_count++;
        }
    }

    // The symbol table and its names grow, so both are written again at the end of the file, followed by a new
    // copy of the section list that points at them. The new symbols go last, so no existing symbol number changes.
    const Elf64_Shdr *symtab = &object.sections[symtab_index];
    u32 names_index = symtab->sh_link;
    const Elf64_Shdr *names = &object.sections[names_index];
    Builder out = {};
    builder_add_n(&out, (const char *)object.data, object.size);
    while (out.count % 8)
        builder_add_n(&out, "", 1);
    u64 new_symtab_offset = out.count;
    builder_add_n(&out, (const char *)object.data + symtab->sh_offset, symtab->sh_size);
    Builder new_names = {};
    builder_add_n(&new_names, (const char *)object.data + names->sh_offset, names->sh_size);
    for (u32 i = 0; i < section_count; i++)
    {
        if (!wants_marker[i])
            continue;
        Elf64_Sym marker = {};
        marker.st_name = (Elf64_Word)new_names.count;
        marker.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_NOTYPE);
        marker.st_other = STV_HIDDEN;
        marker.st_shndx = (Elf64_Section)i;
        builder_add_n(&out, (const char *)&marker, sizeof(marker));
        char *marker_name = elf_marker_name(path, i);
        builder_add_n(&new_names, marker_name, strlen(marker_name) + 1);
        free(marker_name);
    }
    u64 new_symtab_size = out.count - new_symtab_offset;
    u64 new_names_offset = out.count;
    builder_add_n(&out, new_names.data, new_names.count);
    while (out.count % 8)
        builder_add_n(&out, "", 1);
    u64 new_sections_offset = out.count;
    builder_add_n(&out, (const char *)object.sections, sizeof(Elf64_Shdr) * section_count);

    Elf64_Ehdr *header = (Elf64_Ehdr *)out.data;
    header->e_shoff = new_sections_offset;
    Elf64_Shdr *sections = (Elf64_Shdr *)(out.data + new_sections_offset);
    sections[symtab_index].sh_offset = new_symtab_offset;
    sections[symtab_index].sh_size = new_symtab_size;
    sections[names_index].sh_offset = new_names_offset;
    sections[names_index].sh_size = new_names.count;

    bool ok = os_write_file(path, out.data, out.count);
    if (!ok)
        builder_printf(error, "Could not write %s\n", path);
    builder_free(&out);
    builder_free(&new_names);
    free(wants_marker);
    elf_close(&object);
    return ok;
}

enum Elf_External_Kind
{
    ELF_EXTERNAL_MISSING,
    ELF_EXTERNAL_FUNCTION,
    ELF_EXTERNAL_DATA,
    ELF_EXTERNAL_THREAD_LOCAL,
};

// Finds a symbol a patch needs from outside itself: in the program first, then in the libraries it has loaded.
// For a thread-local variable `address` is its offset from the thread pointer.
static Elf_External_Kind elf_find_external(const char *name, bool thread_local_symbol, u64 *address)
{
    Symbol *known = symbol_find(&program_symbols, UNIT_GLOBAL, name);
    if (known)
    {
        *address = known->kind == SYMBOL_FUNCTION ? known->entries.data[0] : known->address;
        if (thread_local_symbol)
            return ELF_EXTERNAL_THREAD_LOCAL;
        return known->kind == SYMBOL_FUNCTION ? ELF_EXTERNAL_FUNCTION : ELF_EXTERNAL_DATA;
    }
    if (thread_local_symbol)
        return ELF_EXTERNAL_MISSING;
    void *found = dlsym(RTLD_DEFAULT, name);
    if (!found)
        return ELF_EXTERNAL_MISSING;
    *address = (u64)found;
    Dl_info info;
    const ElfW(Sym) *entry = nullptr;
    if (dladdr1(found, &info, (void **)&entry, RTLD_DL_SYMENT) && entry && ELF64_ST_TYPE(entry->st_info) == STT_OBJECT)
        return ELF_EXTERNAL_DATA;
    return ELF_EXTERNAL_FUNCTION;
}

// Picks where the next patch will be loaded: an unused stretch of addresses close to the program.
static u64 elf_pick_base(u64 size)
{
    static u64 next;
    const u64 step = 2 * 1024 * 1024;
    size = (size + step - 1) / step * step + step;
    bool upward = elf_program_start < (4ull << 30); // A program at a fixed low address has no room below it.
    if (!next)
        next = upward ? (1ull << 30) : (elf_program_start - (256ull << 20)) / step * step;

    u8 *maps = nullptr;
    size_t maps_size = 0;
    FILE *file = fopen("/proc/self/maps", "r");
    if (file)
    {
        Builder text = {};
        char line[512];
        while (fgets(line, sizeof(line), file))
            builder_add(&text, line);
        fclose(file);
        maps = (u8 *)text.data;
        maps_size = text.count;
    }
    for (int attempt = 0; attempt < 64; attempt++)
    {
        u64 base = upward ? next : next - size;
        next = upward ? next + size : next - size;
        bool free_range = true;
        for (const char *line = (const char *)maps; line && line < (const char *)maps + maps_size && free_range;)
        {
            unsigned long long start = 0, end = 0;
            if (sscanf(line, "%llx-%llx", &start, &end) == 2 && start < base + size && end > base)
                free_range = false;
            const char *newline = strchr(line, '\n');
            line = newline ? newline + 1 : nullptr;
        }
        if (free_range)
        {
            free(maps);
            return base;
        }
    }
    free(maps);
    return upward ? next : next - size;
}

// The command that links patch objects into a library. It also writes the assembly file of stand-ins and adds it
// to the link. Called with the program's symbol table locked.
static void platform_link_command(const Command *command, const Patch_Unit *units, u32 unit_count, const char *library, Array<char *> *out)
{
    Symbol_Table defined = {}, wanted = {};
    Builder stubs = {};
    u64 total_size = 0;
    for (int pass = 0; pass < 2; pass++)
    {
        for (u32 u = 0; u < unit_count; u++)
        {
            Elf object;
            if (!elf_open(&object, units[u].object))
                continue;
            total_size += object.size / 2;
            for (u32 i = 0; i < object.symbol_count; i++)
            {
                const Elf64_Sym *symbol = &object.symbols[i];
                const char *name = object.strings + symbol->st_name;
                if (ELF64_ST_BIND(symbol->st_info) == STB_LOCAL || !name[0])
                    continue;
                if (pass == 0 && symbol->st_shndx != SHN_UNDEF)
                    symbol_add(&defined, 0, str_copy(name), SYMBOL_CONST, 0);
                if (pass == 0 || symbol->st_shndx != SHN_UNDEF || symbol_find(&defined, 0, name) || symbol_find(&wanted, 0, name))
                    continue;
                symbol_add(&wanted, 0, str_copy(name), SYMBOL_CONST, 0);
                // The linker makes these itself for each file it links.
                if (str_eq(name, "_GLOBAL_OFFSET_TABLE_") || str_eq(name, "_DYNAMIC"))
                    continue;
                u64 address = 0;
                Elf_External_Kind kind = elf_find_external(name, ELF64_ST_TYPE(symbol->st_info) == STT_TLS, &address);
                // Destructors of statics are registered against this marker, which normally comes from the C
                // start-up files a patch is linked without.
                if (kind == ELF_EXTERNAL_MISSING && str_eq(name, "__dso_handle"))
                    kind = ELF_EXTERNAL_DATA;
                if (kind == ELF_EXTERNAL_FUNCTION)
                    builder_printf(&stubs,
                                   "    .section hotsplice_stubs,\"ax\",@progbits\n    .p2align 4\n    .hidden \"%s\"\n    .globl \"%s\"\n    .type \"%s\", @function\n\"%s\":\n"
                                   "    jmp *0f(%%rip)\n0:  .quad 0x%llx\n",
                                   name, name, name, name, (unsigned long long)address);
                else if (kind != ELF_EXTERNAL_MISSING)
                    builder_printf(&stubs,
                                   "    .section %s\n    .p2align 3\n    .hidden \"%s\"\n    .globl \"%s\"\n    .type \"%s\", %s\n\"%s\":\n"
                                   "    .zero 8\n",
                                   kind == ELF_EXTERNAL_THREAD_LOCAL ? ".tbss.hotsplice,\"awT\",@nobits" : "hotsplice_data,\"aw\",@nobits", name, name,
                                   name, kind == ELF_EXTERNAL_THREAD_LOCAL ? "@tls_object" : "@object", name);
                // Anything still missing is left for the linker to report by name.
            }
            elf_close(&object);
        }
    }
    builder_add(&stubs, "    .section .note.GNU-stack,\"\",@progbits\n");
    char *stubs_path = str_printf("%s.stubs.s", library);
    os_write_file(stubs_path, builder_text(&stubs), stubs.count);
    builder_free(&stubs);

    array_push(out, command->arguments.data[0]);
    for (u32 i = 1; i < command->arguments.count; i++)
    {
        char *argument = command->arguments.data[i];
        if ((str_eq(argument, "-target") || str_eq(argument, "--sysroot")) && i + 1 < command->arguments.count)
        {
            array_push(out, argument);
            array_push(out, command->arguments.data[++i]);
        }
        else if (str_starts(argument, "--target=") || str_starts(argument, "--sysroot=") || str_eq(argument, "-m64"))
            array_push(out, argument);
    }
    const char *fixed[] = {"-pie", "-nostdlib", "-Wl,--no-relax", "-Wl,-e,0", "-Wl,--no-dynamic-linker", "-Wl,--build-id=none"};
    for (int i = 0; i < 6; i++)
        array_push(out, str_copy(fixed[i]));
    array_push(out, str_printf("-Wl,-Ttext-segment=0x%llx", (unsigned long long)elf_pick_base(total_size * 2 + (1 << 20))));
    array_push(out, str_copy("-o"));
    array_push(out, str_copy(library));
    for (u32 i = 0; i < unit_count; i++)
        array_push(out, str_copy(units[i].object));
    array_push(out, stubs_path);
    array_push(out, (char *)nullptr);
    symbol_table_free(&defined);
    symbol_table_free(&wanted);
}

// --- Loading a patch ---

// The linker marks its output as a program. The loader refuses to load programs, so the two marks are removed.
static bool elf_mark_as_library(const char *path)
{
    u8 *data;
    size_t size;
    if (!os_read_file(path, &data, &size))
        return false;
    Elf64_Ehdr *header = (Elf64_Ehdr *)data;
    header->e_type = ET_DYN;
    Elf64_Phdr *segments = (Elf64_Phdr *)(data + header->e_phoff);
    for (u32 i = 0; i < header->e_phnum; i++)
        if (segments[i].p_type == PT_DYNAMIC)
            for (Elf64_Dyn *entry = (Elf64_Dyn *)(data + segments[i].p_offset); entry->d_tag != DT_NULL; entry++)
                if (entry->d_tag == DT_FLAGS_1)
                    entry->d_un.d_val &= ~(u64)DF_1_PIE;
    bool ok = os_write_file(path, data, size);
    free(data);
    return ok;
}

struct Elf_Atom
{
    u32 section;
    u64 offset;
    u32 symbol;
};

static int elf_atom_compare(const void *a, const void *b)
{
    const Elf_Atom *first = (const Elf_Atom *)a, *second = (const Elf_Atom *)b;
    if (first->section != second->section)
        return first->section < second->section ? -1 : 1;
    return first->offset < second->offset ? -1 : first->offset > second->offset;
}

// The named symbol of an object at or before an offset in one of its sections. Returns nullptr if there is none.
static const Elf64_Sym *elf_symbol_before(const Elf *object, const Array<Elf_Atom> *atoms, u32 section, u64 offset)
{
    u32 low = 0, high = atoms->count;
    while (low < high)
    {
        u32 middle = (low + high) / 2;
        const Elf_Atom *atom = &atoms->data[middle];
        if (atom->section < section || (atom->section == section && atom->offset <= offset))
            low = middle + 1;
        else
            high = middle;
    }
    if (!low || atoms->data[low - 1].section != section)
        return nullptr;
    return &object->symbols[atoms->data[low - 1].symbol];
}

// Makes one object's code and data inside a loaded patch use the real variables and functions.
static bool elf_fix_object(const Elf *object, const char *object_path, i32 unit, Symbol_Table *patch, Symbol_Table *markers,
                           Array<Code_Write> *code, Builder *error)
{
    Array<Elf_Atom> atoms = {};
    for (u32 i = 0; i < object->symbol_count; i++)
        if (elf_symbol_is_usable(object, &object->symbols[i]))
            array_push(&atoms, Elf_Atom{object->symbols[i].st_shndx, object->symbols[i].st_value, i});
    qsort(atoms.data, atoms.count, sizeof(Elf_Atom), elf_atom_compare);

    bool ok = true;
    for (u32 s = 0; s < object->header->e_shnum && ok; s++)
    {
        const Elf64_Shdr *relocs_section = &object->sections[s];
        if (relocs_section->sh_type != SHT_RELA || relocs_section->sh_info >= object->header->e_shnum)
            continue;
        u32 target_section = relocs_section->sh_info;
        if (!(object->sections[target_section].sh_flags & SHF_ALLOC) || str_starts(elf_section_name(object, target_section), ".eh_frame"))
            continue;
        // Where this section is in the loaded patch. No marker there means the linker left the section out, which
        // it does with all but one copy of code that several files define, such as an inline function.
        char *marker_name = elf_marker_name(object_path, target_section);
        Symbol *marker = symbol_find(markers, 0, marker_name);
        free(marker_name);
        if (!marker)
            continue;
        u64 section_address = marker->address;
        const Elf64_Rela *relocs = (const Elf64_Rela *)(object->data + relocs_section->sh_offset);
        u32 reloc_count = (u32)(relocs_section->sh_size / sizeof(Elf64_Rela));
        for (u32 r = 0; r < reloc_count && ok; r++)
        {
            const Elf64_Rela *reloc = &relocs[r];
            u32 type = ELF64_R_TYPE(reloc->r_info);
            bool relative = type == R_X86_64_PC32 || type == R_X86_64_PLT32;
            bool through_slot = type == R_X86_64_GOTPCREL || type == R_X86_64_GOTPCRELX || type == R_X86_64_REX_GOTPCRELX;
            bool pointer = type == R_X86_64_64;
            bool thread_offset = type == R_X86_64_TPOFF32;
            bool thread_slot = type == R_X86_64_GOTTPOFF;
            if (!relative && !through_slot && !pointer && !thread_offset && !thread_slot)
                continue;
            if (ELF64_R_SYM(reloc->r_info) >= object->symbol_count)
                continue;
            const Elf64_Sym *symbol = &object->symbols[ELF64_R_SYM(reloc->r_info)];
            u32 symbol_type = ELF64_ST_TYPE(symbol->st_info);
            const char *name = object->strings + symbol->st_name;

            // Work out the real thing this refers to. `real` is where the symbol's own start should be taken to be.
            u64 real = 0;
            bool is_function = false;
            if (symbol->st_shndx == SHN_UNDEF)
            {
                if (!name[0])
                    continue;
                Symbol *own = symbol_find(patch, UNIT_GLOBAL, name);
                if (own)
                {
                    // Defined by another file of this patch. Only a variable the program already has is re-aimed.
                    Symbol *known = own->kind == SYMBOL_MUTABLE ? program_find(unit, true, name) : nullptr;
                    if (!known || known->kind != SYMBOL_MUTABLE)
                        continue;
                    real = known->address;
                }
                else
                {
                    Elf_External_Kind kind = elf_find_external(name, symbol_type == STT_TLS, &real);
                    if (kind == ELF_EXTERNAL_MISSING)
                        continue;
                    is_function = kind == ELF_EXTERNAL_FUNCTION;
                }
            }
            else if (symbol_type == STT_SECTION)
            {
                // A reference to "this section plus an offset". Each variable has a section of its own, so the
                // section says which variable is meant.
                if (!elf_section_is_mutable(object, symbol->st_shndx))
                    continue;
                i64 offset = relative ? reloc->r_addend + 4 : reloc->r_addend;
                const Elf64_Sym *variable = elf_symbol_before(object, &atoms, symbol->st_shndx, offset > 0 ? (u64)offset : 0);
                if (!variable)
                    continue;
                bool global = !elf_symbol_is_file_local(object, variable);
                Symbol *known = program_find(unit, global, object->strings + variable->st_name);
                if (!known || known->kind != SYMBOL_MUTABLE)
                    continue;
                real = known->address - variable->st_value;
            }
            else
            {
                if (!elf_symbol_is_usable(object, symbol) || !elf_section_is_mutable(object, symbol->st_shndx))
                    continue;
                Symbol *known = program_find(unit, !elf_symbol_is_file_local(object, symbol), name);
                if (!known || known->kind != SYMBOL_MUTABLE)
                    continue;
                real = known->address;
            }

            u64 site = section_address + reloc->r_offset;

            if (relative)
            {
                // Calls to outside functions already go to a stub that jumps there.
                if (is_function)
                    continue;
                if (!x64_set_relative(site, reloc->r_addend, real, code))
                {
                    builder_printf(error, "The patch was loaded too far from %s to reach it\n", name);
                    ok = false;
                }
            }
            else if (through_slot || thread_slot)
            {
                u64 slot = (u64)((i64)site + *(const i32 *)site - reloc->r_addend);
                ok = os_write_data(slot, &real, 8);
            }
            else if (pointer)
            {
                u64 value = real + (u64)reloc->r_addend;
                ok = os_write_data(site, &value, 8);
            }
            else
            {
                Code_Write write = {site, 4, {}};
                i32 value = (i32)((i64)real + reloc->r_addend);
                memcpy(write.bytes, &value, 4);
                array_push(code, write);
            }
        }
    }
    array_free(&atoms);
    return ok;
}

// Loads a patch library and connects it to the running program. On success `image` lists what the patch defines,
// with units numbered as in `units`.
static bool platform_apply_patch(const char *library, const Patch_Unit *units, u32 unit_count, Image *image, Builder *error)
{
    if (!elf_mark_as_library(library))
    {
        builder_printf(error, "Could not rewrite %s\n", library);
        return false;
    }
    void *handle = os_load_library(library, error);
    if (!handle)
        return false;
    struct link_map *map = nullptr;
    Elf loaded;
    if (dlinfo(handle, RTLD_DI_LINKMAP, &map) != 0 || !map || !elf_open(&loaded, library) || !loaded.symbols)
    {
        builder_printf(error, "Could not read %s after loading it\n", library);
        return false;
    }
    u64 bias = map->l_addr;
    Elf_Groups groups;
    elf_read_groups(&loaded, &groups);

    Elf *objects = (Elf *)mem_alloc(sizeof(Elf) * (unit_count + 1));
    bool *taken = (bool *)mem_alloc(groups.files.count + 1);
    i32 *unit_of_group = (i32 *)mem_alloc(sizeof(i32) * (groups.files.count + 1));
    for (u32 g = 0; g < groups.files.count; g++)
        unit_of_group[g] = -1;
    bool ok = true;
    for (u32 u = 0; u < unit_count; u++)
    {
        if (!elf_open(&objects[u], units[u].object))
        {
            builder_printf(error, "Could not read %s\n", units[u].object);
            ok = false;
            continue;
        }
        i32 group = elf_match_group(&objects[u], &groups, taken);
        if (group >= 0)
        {
            taken[group] = true;
            unit_of_group[group] = units[u].unit;
        }
    }

    // List what the patch defines. Thread-local variables it adds are left out: only ones the program already
    // had are supported, and those are re-aimed below.
    Symbol_Table patch = {}, markers = {};
    for (u32 i = 0; i < loaded.symbol_count && ok; i++)
    {
        const Elf64_Sym *symbol = &loaded.symbols[i];
        const char *symbol_name = loaded.strings + symbol->st_name;
        if (str_starts(symbol_name, ELF_MARKER_PREFIX) && symbol->st_shndx != SHN_UNDEF)
            symbol_add(&markers, 0, symbol_name, SYMBOL_CONST, symbol->st_value + bias);
        if (!elf_symbol_is_usable(&loaded, symbol) || ELF64_ST_TYPE(symbol->st_info) == STT_TLS)
            continue;
        // The stand-ins for the program's own functions and variables are not things the patch defines.
        if (str_starts(elf_section_name(&loaded, symbol->st_shndx), "hotsplice_"))
            continue;
        bool global = !elf_symbol_is_file_local(&loaded, symbol);
        i32 group = groups.group_of[i];
        i32 unit = global || group < 0 ? -1 : unit_of_group[group];
        if (!global && unit < 0)
            continue;
        Image_Symbol *out = array_add(&image->symbols);
        out->name = loaded.strings + symbol->st_name;
        out->address = symbol->st_value + bias;
        out->kind = elf_symbol_kind(&loaded, symbol);
        out->global = global;
        out->unit = unit;
        symbol_add(&patch, global ? UNIT_GLOBAL : unit, out->name, out->kind, out->address);
    }

    Array<Code_Write> code = {};
    for (u32 u = 0; u < unit_count && ok; u++)
        ok = elf_fix_object(&objects[u], units[u].object, units[u].unit, &patch, &markers, &code, error);
    if (ok && !os_write_code(code.data, code.count))
    {
        builder_add(error, "Could not write into the patch's code\n");
        ok = false;
    }
    array_free(&code);
    for (u32 u = 0; u < unit_count; u++)
        elf_close(&objects[u]);
    free(objects);
    free(taken);
    free(unit_of_group);
    symbol_table_free(&patch);
    symbol_table_free(&markers);
    elf_free_groups(&groups);
    // `loaded` is kept: the names in `image` and in the program's symbol table point into it.
    return ok;
}
