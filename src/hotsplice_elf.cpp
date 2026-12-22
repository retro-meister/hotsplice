// Linux: reading symbols from ELF files, linking a patch next to the program, and making a loaded patch use the
// running program's functions and variables.
//
// A patch is linked as a position-independent executable at an address hotsplice picks, within 2 GB of the module it
// is for, and then loaded like a shared library. Everything the patch needs from outside is given a stand-in in a small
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
// The name of the slot a stand-in jumps through, for a symbol nothing had yet when the patch was linked.
static const char *const ELF_LATE_PREFIX = "hotsplice.late.";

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

// One module of the running program: the executable, or a shared library that was loaded with it.
struct Elf_Module
{
    char *path;
    Elf elf;
    Elf_Groups groups;
    u64 bias;     // Added to addresses in the file to get addresses in memory.
    u64 start;    // The lowest address the module occupies, and the first one past it.
    u64 end;
    bool has_tls; // Its thread-local variables can be reached from the thread pointer.
    i64 tls_bias; // A thread-local variable is at (thread pointer + this + its value in the file, which counts from
                  // the start of the module's thread-local block).
};

static Array<Elf_Module> elf_modules; // The executable is first.

static u64 elf_thread_pointer()
{
    u64 pointer;
    __asm__("mov %%fs:0, %0" : "=r"(pointer));
    return pointer;
}

// The system's own libraries are never patched, and reading their symbols would only slow the start.
static bool elf_path_is_system(const char *path)
{
    return str_starts(path, "/usr/") || str_starts(path, "/lib/") || str_starts(path, "/lib64/") || str_starts(path, "/lib32/") ||
           str_starts(path, "/nix/") || str_starts(path, "/snap/");
}

// Called by the loader for every loaded file, the program first. Keeps the ones that have a symbol table.
static int elf_collect_module(struct dl_phdr_info *info, size_t, void *)
{
    bool is_program = elf_modules.count == 0;
    char *path = is_program ? os_executable_path() : (info->dlpi_name && info->dlpi_name[0] == '/' ? os_real_path(info->dlpi_name) : nullptr);
    Elf_Module module = {};
    if (!path || (!is_program && elf_path_is_system(path)) || !elf_open(&module.elf, path))
    {
        free(path);
        return is_program; // Without the program there is nothing to do, so stop there.
    }
    if (!module.elf.symbols)
    {
        elf_close(&module.elf);
        free(path);
        return is_program;
    }
    module.path = path;
    module.bias = info->dlpi_addr;
    module.start = ~0ull;
    for (int i = 0; i < info->dlpi_phnum; i++)
    {
        const ElfW(Phdr) *segment = &info->dlpi_phdr[i];
        if (segment->p_type == PT_LOAD)
        {
            u64 from = info->dlpi_addr + segment->p_vaddr;
            if (from < module.start)
                module.start = from;
            if (from + segment->p_memsz > module.end)
                module.end = from + segment->p_memsz;
        }
        if (segment->p_type != PT_TLS || !segment->p_align)
            continue;
        if (is_program)
        {
            // The same arithmetic the C library uses to place the program's thread-local block below the thread pointer.
            u64 first_byte = (0 - (segment->p_vaddr & (segment->p_align - 1))) & (segment->p_align - 1);
            u64 block = segment->p_memsz - first_byte + segment->p_align - 1;
            module.tls_bias = -(i64)(block / segment->p_align * segment->p_align + first_byte);
            module.has_tls = true;
        }
        else if (info->dlpi_tls_data)
        {
            // A library loaded with the program has its block at the same distance below the thread pointer in
            // every thread. The loader says where this thread's block is. A library loaded later has its blocks
            // anywhere, and its thread-local variables are left alone.
            module.tls_bias = (i64)(u64)info->dlpi_tls_data - (i64)elf_thread_pointer();
            module.has_tls = module.tls_bias < 0 && module.tls_bias > -(i64)(64 << 20);
        }
    }
    array_push(&elf_modules, module);
    return 0;
}

// Names in a program's symbol table can carry a version, as in "stdout@GLIBC_2.2.5".
static const char *elf_plain_name(const char *name)
{
    const char *at = strchr(name, '@');
    return at ? str_copy_n(name, (size_t)(at - name)) : name;
}

// 32 hex digits that change whenever the file is linked again.
static void elf_build_id(const Elf *elf, const char *path, char *build_id)
{
    for (u32 i = 0; i < elf->header->e_shnum; i++)
    {
        const Elf64_Shdr *section = &elf->sections[i];
        if (section->sh_type != SHT_NOTE || !str_eq(elf_section_name(elf, i), ".note.gnu.build-id"))
            continue;
        memset(build_id, '0', 32);
        build_id[32] = 0;
        const Elf64_Nhdr *note = (const Elf64_Nhdr *)(elf->data + section->sh_offset);
        const u8 *bytes = (const u8 *)(note + 1) + ((note->n_namesz + 3) & ~3u);
        for (u32 b = 0; b < note->n_descsz && b < 16; b++)
            snprintf(build_id + b * 2, 3, "%02x", bytes[b]);
        return;
    }
    snprintf(build_id, 33, "%016llx%016llx", (unsigned long long)os_file_time(path), (unsigned long long)elf->size);
}

// Lists the symbols of every module. Units are not known yet: each file-local symbol carries its group number in
// `unit` until elf_assign_units() has matched the groups to compile commands.
static bool platform_read_program(Image *image, Builder *error)
{
    dl_iterate_phdr(elf_collect_module, nullptr);
    if (!elf_modules.count)
    {
        builder_add(error, "The program has no symbol table. Do not strip it.\n");
        return false;
    }

    // When two modules export the same name, every module uses the definition of the one loaded first. That is
    // also how a library's variable ends up living in the program, when the program's code addresses it directly.
    Symbol_Table exported_before = {};
    for (u32 m = 0; m < elf_modules.count; m++)
    {
        Elf_Module *module = &elf_modules[m];
        const Elf *elf = &module->elf;
        elf_read_groups(elf, &module->groups);
        Image_Module *out_module = array_add(&image->modules);
        out_module->path = str_copy(module->path);
        elf_build_id(elf, module->path, out_module->build_id);

        Symbol_Table exports = {};
        for (u32 i = 0; i < elf->header->e_shnum; i++)
        {
            const Elf64_Shdr *section = &elf->sections[i];
            if (section->sh_type != SHT_DYNSYM)
                continue;
            const Elf64_Sym *symbols = (const Elf64_Sym *)(elf->data + section->sh_offset);
            const char *strings = (const char *)elf->data + elf->sections[section->sh_link].sh_offset;
            for (u32 d = 0; d < section->sh_size / sizeof(Elf64_Sym); d++)
                if (symbols[d].st_shndx != SHN_UNDEF && ELF64_ST_BIND(symbols[d].st_info) != STB_LOCAL && strings[symbols[d].st_name])
                    symbol_add(&exports, 0, strings + symbols[d].st_name, SYMBOL_CONST, 0);
        }

        for (u32 i = 0; i < elf->symbol_count; i++)
        {
            const Elf64_Sym *symbol = &elf->symbols[i];
            if (!elf_symbol_is_usable(elf, symbol))
                continue;
            bool thread_local_symbol = ELF64_ST_TYPE(symbol->st_info) == STT_TLS;
            if (thread_local_symbol && !module->has_tls)
                continue;
            bool global = !elf_symbol_is_file_local(elf, symbol);
            const char *name = global ? elf_plain_name(elf->strings + symbol->st_name) : elf->strings + symbol->st_name;
            bool exported = global && ELF64_ST_BIND(symbol->st_info) != STB_LOCAL && symbol_find(&exports, 0, name);
            if (exported && symbol_find(&exported_before, 0, name))
                continue;
            Image_Symbol *out = array_add(&image->symbols);
            out->global = global;
            out->exported = exported;
            out->module = m;
            out->name = name;
            out->kind = elf_symbol_kind(elf, symbol);
            out->address = thread_local_symbol ? (u64)((i64)symbol->st_value + module->tls_bias) : symbol->st_value + module->bias;
            out->unit = module->groups.group_of[i];
        }
        for (u32 i = 0; i < exports.symbols.count; i++)
            symbol_add(&exported_before, 0, exports.symbols[i].name, SYMBOL_CONST, 0);
        symbol_table_free(&exports);
    }
    symbol_table_free(&exported_before);
    return true;
}

// Works out which compile command produced which part of which module, by matching each command's object file
// against the modules' symbol groups. Fills `image->units` and gives every file-local symbol its unit. An object
// that is linked into two modules becomes two units.
static void elf_assign_units(Image *image, Array<Command> *commands)
{
    u32 module_count = elf_modules.count;
    Symbol_Table globals = {}; // The functions each module defines, filed under the module's number.
    for (u32 i = 0; i < image->symbols.count; i++)
        if (image->symbols[i].global)
            symbol_add(&globals, (i32)image->symbols[i].module, image->symbols[i].name, SYMBOL_CONST, 0);
    bool **taken = (bool **)mem_alloc(sizeof(bool *) * module_count);
    i32 **unit_of_group = (i32 **)mem_alloc(sizeof(i32 *) * module_count);
    for (u32 m = 0; m < module_count; m++)
    {
        u32 group_count = elf_modules[m].groups.files.count;
        taken[m] = (bool *)mem_alloc(group_count + 1);
        unit_of_group[m] = (i32 *)mem_alloc(sizeof(i32) * (group_count + 1));
        for (u32 g = 0; g < group_count; g++)
            unit_of_group[m][g] = -1;
    }
    i32 *group_in = (i32 *)mem_alloc(sizeof(i32) * module_count);
    u32 *globals_in = (u32 *)mem_alloc(sizeof(u32) * module_count);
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
        // The modules whose symbol groups include this object's local symbols have it.
        bool any_group = false;
        for (u32 m = 0; m < module_count; m++)
        {
            group_in[m] = elf_match_group(&object, &elf_modules[m].groups, taken[m]);
            any_group = any_group || group_in[m] >= 0;
        }
        // An object without local symbols has no group. It is part of the modules that define the most of its
        // global functions: two modules can each have a function of the same name, so one match is not enough.
        u32 most = 0;
        for (u32 m = 0; m < module_count && !any_group; m++)
        {
            globals_in[m] = 0;
            for (u32 i = 0; i < object.symbol_count; i++)
            {
                const Elf64_Sym *symbol = &object.symbols[i];
                if (ELF64_ST_BIND(symbol->st_info) == STB_GLOBAL && ELF64_ST_TYPE(symbol->st_info) == STT_FUNC &&
                    elf_symbol_is_usable(&object, symbol))
                    globals_in[m] += symbol_find(&globals, (i32)m, object.strings + symbol->st_name) != nullptr;
            }
            if (globals_in[m] > most)
                most = globals_in[m];
        }
        for (u32 m = 0; m < module_count; m++)
        {
            i32 group = group_in[m];
            if (any_group ? group < 0 : (!most || globals_in[m] != most))
                continue;
            if (group >= 0)
            {
                taken[m][group] = true;
                unit_of_group[m][group] = (i32)image->units.count;
            }
            Image_Unit *unit = array_add(&image->units);
            unit->source = str_copy(command->file);
            unit->object = str_copy(command->output);
            unit->module = m;
        }
        elf_close(&object);
    }
    for (u32 i = 0; i < image->symbols.count; i++)
    {
        Image_Symbol *symbol = &image->symbols[i];
        if (!symbol->global && symbol->unit >= 0)
            symbol->unit = unit_of_group[symbol->module][symbol->unit];
    }
    for (u32 m = 0; m < module_count; m++)
    {
        free(taken[m]);
        free(unit_of_group[m]);
    }
    free(taken);
    free(unit_of_group);
    free(group_in);
    free(globals_in);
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

// Finds a symbol a patch for `module` needs from outside itself: in the program's modules first, then in the other
// libraries it has loaded. For a thread-local variable `address` is its offset from the thread pointer.
static Elf_External_Kind elf_find_external(u32 module, const char *name, bool thread_local_symbol, u64 *address)
{
    Symbol *known = program_find_global(module, name);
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

struct Elf_Range
{
    u64 start, end;
};

// Address ranges already handed to patches. A patch is loaded a moment after it is linked, so until then its
// range does not show among the process's mappings.
static Array<Elf_Range> elf_given;

// Returns the mapping or handed-out range that overlaps the given addresses, or nullptr if they are free.
static const Elf_Range *elf_find_overlap(const Array<Elf_Range> *used, u64 start, u64 end)
{
    for (u32 i = 0; i < used->count; i++)
        if (used->data[i].start < end && used->data[i].end > start)
            return &used->data[i];
    return nullptr;
}

// Picks where the next patch for a module will be loaded: an unused stretch of addresses within reach of it.
static u64 elf_pick_base(u32 module, u64 size)
{
    const u64 step = 2 * 1024 * 1024;
    const u64 reach = 1792ull << 20; // Every byte of the module must be within 2 GB of every byte of the patch.
    const u64 margin = 64ull << 20;  // Room left for the process's own new mappings, which go beside existing ones.
    size = (size + step - 1) / step * step + step;
    const Elf_Module *target = &elf_modules[module];

    Array<Elf_Range> used = {};
    for (u32 i = 0; i < elf_given.count; i++)
        array_push(&used, elf_given[i]);
    FILE *file = fopen("/proc/self/maps", "r");
    if (file)
    {
        char line[512];
        while (fgets(line, sizeof(line), file))
        {
            unsigned long long start = 0, end = 0;
            if (sscanf(line, "%llx-%llx", &start, &end) == 2)
                array_push(&used, Elf_Range{start, end});
        }
        fclose(file);
    }

    u64 found = 0;
    // Below the module first. A program at a fixed low address has no room below it.
    if (target->start >= (4ull << 30))
    {
        u64 base = (target->start - 4 * margin - size) / step * step;
        while (!found && target->end - base <= reach)
        {
            const Elf_Range *overlap = elf_find_overlap(&used, base, base + size);
            if (!overlap)
                found = base;
            else
                base = (overlap->start - margin - size) / step * step;
        }
    }
    u64 base = target->start < (4ull << 30) ? (1ull << 30) : (target->end + 4 * margin + step - 1) / step * step;
    while (!found && base + size - target->start <= reach)
    {
        const Elf_Range *overlap = elf_find_overlap(&used, base, base + size);
        if (!overlap)
            found = base;
        else
            base = (overlap->end + margin + step - 1) / step * step;
    }
    array_free(&used);
    // With nothing free the patch still links. It then loads wherever there is room, and applying it reports that
    // it is out of reach.
    if (!found)
        found = base;
    array_push(&elf_given, Elf_Range{found, found + size});
    return found;
}

// The command that links patch objects into a library. It also writes the assembly file of stand-ins and adds it
// to the link. Called with the program's symbol table locked.
static void platform_link_command(const Command *command, u32 module, const Patch_Unit *units, u32 unit_count, const char *library, Array<char *> *out)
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
                Elf_External_Kind kind = elf_find_external(module, name, ELF64_ST_TYPE(symbol->st_info) == STT_TLS, &address);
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
                else if (ELF64_ST_TYPE(symbol->st_info) != STT_TLS && ELF64_ST_BIND(symbol->st_info) == STB_GLOBAL)
                    // Nothing has it yet. Another module's patch from the same reload may bring it, and that one
                    // is loaded first, so the address is filled in when this patch is loaded.
                    builder_printf(&stubs,
                                   "    .section hotsplice_stubs,\"ax\",@progbits\n    .p2align 4\n    .hidden \"%s\"\n    .globl \"%s\"\n    .type \"%s\", @function\n\"%s\":\n"
                                   "    jmp *\"%s%s\"(%%rip)\n    .hidden \"%s%s\"\n    .globl \"%s%s\"\n\"%s%s\":\n    .quad 0\n",
                                   name, name, name, name, ELF_LATE_PREFIX, name, ELF_LATE_PREFIX, name, ELF_LATE_PREFIX, name, ELF_LATE_PREFIX,
                                   name);
                // A thread-local variable that is still missing is left for the linker to report by name, and a weak
                // symbol may be missing.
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
    array_push(out, str_printf("-Wl,-Ttext-segment=0x%llx", (unsigned long long)elf_pick_base(module, total_size * 2 + (1 << 20))));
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
static bool elf_fix_object(u32 module, const Elf *object, const char *object_path, i32 unit, Symbol_Table *patch, Symbol_Table *markers,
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
            bool thread_offset = type == R_X86_64_TPOFF32 || type == R_X86_64_DTPOFF32;
            bool thread_slot = type == R_X86_64_GOTTPOFF;
            // Code of a shared library calls a function to get a thread-local variable's address. Linked into a
            // patch, the call has become "thread pointer plus offset", with the offset 8 bytes further on.
            bool thread_call = type == R_X86_64_TLSGD;
            if (!relative && !through_slot && !pointer && !thread_offset && !thread_slot && !thread_call)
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
                    Symbol *known = own->kind == SYMBOL_MUTABLE ? program_find_global(module, name) : nullptr;
                    if (!known || known->kind != SYMBOL_MUTABLE)
                        continue;
                    real = known->address;
                }
                else
                {
                    Elf_External_Kind kind = elf_find_external(module, name, symbol_type == STT_TLS, &real);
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
                Symbol *known = program_find(module, unit, global, object->strings + variable->st_name);
                if (!known || known->kind != SYMBOL_MUTABLE)
                    continue;
                real = known->address - variable->st_value;
            }
            else
            {
                if (!elf_symbol_is_usable(object, symbol) || !elf_section_is_mutable(object, symbol->st_shndx))
                    continue;
                Symbol *known = program_find(module, unit, !elf_symbol_is_file_local(object, symbol), name);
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
                Code_Write write = {thread_call ? site + 8 : site, 4, {}};
                i32 value = (i32)((i64)real + reloc->r_addend + (thread_call ? 4 : 0));
                memcpy(write.bytes, &value, 4);
                array_push(code, write);
            }
        }
    }
    array_free(&atoms);
    return ok;
}

// Loads a patch library for `module` and connects it to the running program. On success `image` lists what the
// patch defines, with units numbered as in `units`.
static bool platform_apply_patch(u32 module, const char *library, const Patch_Unit *units, u32 unit_count, Image *image, Builder *error)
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
    Array<Code_Write> code = {};
    for (u32 i = 0; i < loaded.symbol_count && ok; i++)
    {
        const Elf64_Sym *symbol = &loaded.symbols[i];
        const char *symbol_name = loaded.strings + symbol->st_name;
        if (str_starts(symbol_name, ELF_MARKER_PREFIX) && symbol->st_shndx != SHN_UNDEF)
            symbol_add(&markers, 0, symbol_name, SYMBOL_CONST, symbol->st_value + bias);
        if (str_starts(symbol_name, ELF_LATE_PREFIX) && symbol->st_shndx != SHN_UNDEF)
        {
            // A symbol nothing had when the patch was linked. By now a patch loaded before this one may.
            const char *wanted = symbol_name + strlen(ELF_LATE_PREFIX);
            u64 address = 0;
            Elf_External_Kind kind = elf_find_external(module, wanted, false, &address);
            if (kind == ELF_EXTERNAL_MISSING)
            {
                builder_printf(error, "Undefined symbol %s: it is not in the program and not in a library the program has loaded. "
                                      "Build and restart the program to use it.\n",
                               wanted);
                ok = false;
            }
            else if (kind == ELF_EXTERNAL_FUNCTION)
            {
                Code_Write write = {symbol->st_value + bias, 8, {}};
                memcpy(write.bytes, &address, 8);
                array_push(&code, write);
            }
            continue;
        }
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
        // A patch is linked like a program, which keeps "default" on the names a shared library would export.
        out->exported = global && ELF64_ST_BIND(symbol->st_info) != STB_LOCAL && ELF64_ST_VISIBILITY(symbol->st_other) == STV_DEFAULT;
        out->unit = unit;
        symbol_add(&patch, global ? UNIT_GLOBAL : unit, out->name, out->kind, out->address);
    }

    for (u32 u = 0; u < unit_count && ok; u++)
        ok = elf_fix_object(module, &objects[u], units[u].object, units[u].unit, &patch, &markers, &code, error);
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
