// macOS: reading symbols from Mach-O images, preparing objects for a patch, and making a loaded patch use the
// running program's functions and variables.

#include <mach-o/arm64/reloc.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach-o/reloc.h>
#include <mach-o/stab.h>

static const char *PLATFORM_LIBRARY_SUFFIX = ".dylib";
static const char *PLATFORM_OBJECT_SUFFIX = ".o";

struct Macho_Section
{
    char segment[17];
    char name[17];
    u64 address;
    u64 size;
    u32 flags;
    u32 first_indirect; // Pointer sections: index of their first entry in the indirect symbol table.
    u32 reloc_offset;
    u32 reloc_count;
};

// A Mach-O file in memory, or an image the loader has mapped.
struct Macho
{
    const u8 *file; // Start of the file for an object; nullptr for a loaded image.
    i64 slide;      // Added to addresses in a loaded image.
    Array<Macho_Section> sections;
    const struct nlist_64 *symbols;
    u32 symbol_count;
    const char *strings;
    const u32 *indirect;
    u32 indirect_count;
    u8 uuid[16];
};

static bool macho_open(Macho *macho, const mach_header_64 *header, bool loaded, i64 slide)
{
    *macho = {};
    if (header->magic != MH_MAGIC_64)
        return false;
    macho->file = loaded ? nullptr : (const u8 *)header;
    macho->slide = slide;
    const u8 *link_edit = (const u8 *)header; // Where file offset 0 of the symbol data sits in memory.
    const symtab_command *symtab = nullptr;
    const dysymtab_command *dysymtab = nullptr;
    const load_command *command = (const load_command *)(header + 1);
    for (u32 i = 0; i < header->ncmds; i++, command = (const load_command *)((const u8 *)command + command->cmdsize))
    {
        if (command->cmd == LC_SEGMENT_64)
        {
            const segment_command_64 *segment = (const segment_command_64 *)command;
            if (loaded && str_eq(segment->segname, SEG_LINKEDIT))
                link_edit = (const u8 *)(segment->vmaddr + (u64)slide - segment->fileoff);
            const section_64 *section = (const section_64 *)(segment + 1);
            for (u32 s = 0; s < segment->nsects; s++, section++)
            {
                Macho_Section *out = array_add(&macho->sections);
                memcpy(out->segment, section->segname, 16);
                memcpy(out->name, section->sectname, 16);
                out->address = section->addr;
                out->size = section->size;
                out->flags = section->flags;
                out->first_indirect = section->reserved1;
                out->reloc_offset = section->reloff;
                out->reloc_count = section->nreloc;
            }
        }
        else if (command->cmd == LC_SYMTAB)
            symtab = (const symtab_command *)command;
        else if (command->cmd == LC_DYSYMTAB)
            dysymtab = (const dysymtab_command *)command;
        else if (command->cmd == LC_UUID)
            memcpy(macho->uuid, ((const uuid_command *)command)->uuid, 16);
    }
    if (!symtab)
        return false;
    macho->symbols = (const struct nlist_64 *)(link_edit + symtab->symoff);
    macho->symbol_count = symtab->nsyms;
    macho->strings = (const char *)(link_edit + symtab->stroff);
    if (dysymtab)
    {
        macho->indirect = (const u32 *)(link_edit + dysymtab->indirectsymoff);
        macho->indirect_count = dysymtab->nindirectsyms;
    }
    return true;
}

static Symbol_Kind macho_section_kind(const Macho_Section *section)
{
    u32 type = section->flags & SECTION_TYPE;
    if (section->flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS))
        return SYMBOL_FUNCTION;
    if (type == S_ZEROFILL || type == S_THREAD_LOCAL_ZEROFILL)
        return SYMBOL_MUTABLE;
    bool plain = type == S_REGULAR || type == S_THREAD_LOCAL_REGULAR || type == S_THREAD_LOCAL_VARIABLES;
    if (plain && str_eq(section->segment, "__DATA") && !str_eq(section->name, "__const"))
        return SYMBOL_MUTABLE;
    return SYMBOL_CONST;
}

static bool macho_section_is_thread_local(const Macho_Section *section)
{
    u32 type = section->flags & SECTION_TYPE;
    return type >= S_THREAD_LOCAL_REGULAR && type <= S_THREAD_LOCAL_INIT_FUNCTION_POINTERS;
}

// A patch is linked from the changed files of a module only, and names things in the module's other files. Most
// of those names go through a pointer that hotsplice fills in after loading. A name with hidden visibility does
// not: the compiler addresses it directly, and the linker refuses that for a name it cannot find. Such a name gets
// a stand-in, in sections of its own so it can be told apart from what the patch really defines. See
// macho_write_stand_ins().
static const char *const MACHO_STAND_IN_CODE = "__hs_stubs";
static const char *const MACHO_STAND_IN_DATA = "__hs_data";
static const char *const MACHO_STAND_IN_POINTER = "hotsplice.to.";

static bool macho_section_is_stand_in(const Macho_Section *section)
{
    return str_eq(section->name, MACHO_STAND_IN_CODE) || str_eq(section->name, MACHO_STAND_IN_DATA);
}

// Names the compiler made up for its own use start with 'l' or 'L'. Real C names start with '_'.
static bool macho_name_is_private(const char *name)
{
    return name[0] == 'l' || name[0] == 'L' || !name[0];
}

// True for a symbol every file of its module can name. That includes one with hidden visibility: the linker
// stops listing it as external once the module is linked, but keeps the mark that says it used to be.
static bool macho_symbol_is_global(const struct nlist_64 *symbol)
{
    return symbol->n_type & (N_EXT | N_PEXT);
}

struct Macho_Owner
{
    u64 address;
    i32 unit;
};

static int macho_owner_compare(const void *a, const void *b)
{
    u64 first = ((const Macho_Owner *)a)->address, second = ((const Macho_Owner *)b)->address;
    return first < second ? -1 : first > second;
}

// Lists the functions and variables of an image. The debug map the linker leaves in the symbol table says which
// object file each one came from, which is what tells apart two `static int count` in different files.
static void macho_read_image(Macho *macho, Image *image)
{
    Array<Macho_Owner> owners = {};
    i32 unit = -1;
    const char *folder = "";
    for (u32 i = 0; i < macho->symbol_count; i++)
    {
        const struct nlist_64 *symbol = &macho->symbols[i];
        if (!(symbol->n_type & N_STAB))
            continue;
        const char *name = macho->strings + symbol->n_un.n_strx;
        switch (symbol->n_type)
        {
        case N_SO:
            if (!name[0])
            {
                unit = -1;
                folder = "";
            }
            else if (str_ends(name, "/"))
                folder = name;
            else
            {
                unit = (i32)image->units.count;
                Image_Unit *out = array_add(&image->units);
                char *joined = path_join(folder, name);
                out->source = os_real_path(joined);
                out->object = str_copy("");
                free(joined);
            }
            break;
        case N_OSO:
            if (unit >= 0)
            {
                free(image->units[(u32)unit].object);
                image->units[(u32)unit].object = os_real_path(name);
            }
            break;
        case N_FUN:
            if (name[0] && unit >= 0)
                array_push(&owners, Macho_Owner{symbol->n_value + (u64)macho->slide, unit});
            break;
        case N_STSYM:
            if (unit >= 0)
                array_push(&owners, Macho_Owner{symbol->n_value + (u64)macho->slide, unit});
            break;
        }
    }
    qsort(owners.data, owners.count, sizeof(Macho_Owner), macho_owner_compare);

    for (u32 i = 0; i < macho->symbol_count; i++)
    {
        const struct nlist_64 *symbol = &macho->symbols[i];
        if ((symbol->n_type & N_STAB) || (symbol->n_type & N_TYPE) != N_SECT)
            continue;
        const char *name = macho->strings + symbol->n_un.n_strx;
        if (macho_name_is_private(name) || symbol->n_sect == 0 || symbol->n_sect > macho->sections.count)
            continue;
        if (macho_section_is_stand_in(&macho->sections[symbol->n_sect - 1u]))
            continue;
        Image_Symbol *out = array_add(&image->symbols);
        out->name = name;
        out->address = symbol->n_value + (u64)macho->slide;
        out->kind = macho_section_kind(&macho->sections[symbol->n_sect - 1u]);
        out->global = macho_symbol_is_global(symbol);
        out->exported = (symbol->n_type & N_EXT) && !(symbol->n_type & N_PEXT);
        out->unit = -1;
        if (!out->global)
        {
            u32 low = 0, high = owners.count;
            while (low < high)
            {
                u32 middle = (low + high) / 2;
                if (owners[middle].address < out->address)
                    low = middle + 1;
                else
                    high = middle;
            }
            if (low < owners.count && owners[low].address == out->address)
                out->unit = owners[low].unit;
        }
    }
    array_free(&owners);
}

// Adds one loaded image to `image` as a module, if it has a symbol table that says which files it was built from.
static bool macho_read_module(Image *image, const mach_header_64 *header, i64 slide, const char *path)
{
    Macho macho;
    if (!macho_open(&macho, header, true, slide))
        return false;
    Image found = {};
    macho_read_image(&macho, &found);
    if (found.units.count)
    {
        u32 module = image->modules.count, first_unit = image->units.count;
        Image_Module *out = array_add(&image->modules);
        out->path = os_real_path(path);
        for (int i = 0; i < 16; i++)
            snprintf(out->build_id + i * 2, 3, "%02x", macho.uuid[i]);
        for (u32 i = 0; i < found.units.count; i++)
        {
            found.units[i].module = module;
            array_push(&image->units, found.units[i]);
        }
        for (u32 i = 0; i < found.symbols.count; i++)
        {
            found.symbols[i].module = module;
            if (found.symbols[i].unit >= 0)
                found.symbols[i].unit += (i32)first_unit;
            array_push(&image->symbols, found.symbols[i]);
        }
    }
    bool is_module = found.units.count > 0;
    array_free(&found.units); // The strings now belong to `image`.
    array_free(&found.symbols);
    array_free(&macho.sections);
    return is_module;
}

// Reads the running program: the executable first, then every shared library loaded with it that was built with
// debug information. The system's own libraries are left out.
static bool platform_read_program(Image *image, Builder *error)
{
    const mach_header_64 *program = (const mach_header_64 *)_NSGetMachExecuteHeader();
    for (int pass = 0; pass < 2; pass++)
        for (u32 i = 0; i < _dyld_image_count(); i++)
        {
            const mach_header_64 *header = (const mach_header_64 *)_dyld_get_image_header(i);
            const char *path = _dyld_get_image_name(i);
            bool is_program = (const void *)header == (const void *)program;
            if (is_program != (pass == 0) || !header || !path)
                continue;
            if (!is_program && ((header->flags & MH_DYLIB_IN_CACHE) || str_starts(path, "/usr/lib/") || str_starts(path, "/System/")))
                continue;
            bool is_module = macho_read_module(image, header, _dyld_get_image_vmaddr_slide(i), path);
            if (is_program && !is_module)
            {
                builder_add(error, "The program has no debug information. Build it with -g and do not strip it.\n");
                return false;
            }
        }
    if (!image->modules.count)
    {
        builder_add(error, "Could not find the program among the loaded images\n");
        return false;
    }
    return true;
}

// Changes a freshly compiled object so it can become a patch:
//  - Every symbol it needs from elsewhere becomes optional. The loader then accepts the patch even though the
//    program does not export those symbols, and hotsplice fills them in itself afterwards.
//  - Its start-up code is switched off, so loading the patch does not construct the file's globals a second time.
//  - The compiler's hints for the linker are removed. With them the linker rewrites address computations into
//    shorter forms that could not be re-aimed at the program's variables afterwards.
static bool platform_prepare_object(const char *path, Builder *error)
{
    u8 *data;
    size_t size;
    if (!os_read_file(path, &data, &size))
    {
        builder_printf(error, "Could not read %s\n", path);
        return false;
    }
    mach_header_64 *header = (mach_header_64 *)data;
    if (size < sizeof(*header) || header->magic != MH_MAGIC_64)
    {
        builder_printf(error, "%s is not a 64-bit Mach-O object\n", path);
        free(data);
        return false;
    }
    load_command *command = (load_command *)(header + 1);
    for (u32 i = 0; i < header->ncmds; i++, command = (load_command *)((u8 *)command + command->cmdsize))
    {
        if (command->cmd == LC_SEGMENT_64)
        {
            segment_command_64 *segment = (segment_command_64 *)command;
            section_64 *section = (section_64 *)(segment + 1);
            for (u32 s = 0; s < segment->nsects; s++, section++)
            {
                u32 type = section->flags & SECTION_TYPE;
                if (type == S_MOD_INIT_FUNC_POINTERS || type == S_MOD_TERM_FUNC_POINTERS || type == S_INIT_FUNC_OFFSETS)
                    section->flags = (section->flags & ~(u32)SECTION_TYPE) | S_REGULAR;
            }
        }
        else if (command->cmd == LC_LINKER_OPTIMIZATION_HINT)
            ((linkedit_data_command *)command)->datasize = 0;
        else if (command->cmd == LC_SYMTAB)
        {
            symtab_command *symtab = (symtab_command *)command;
            struct nlist_64 *symbols = (struct nlist_64 *)(data + symtab->symoff);
            for (u32 s = 0; s < symtab->nsyms; s++)
                if (!(symbols[s].n_type & N_STAB) && (symbols[s].n_type & N_TYPE) == N_UNDF)
                    symbols[s].n_desc |= N_WEAK_REF;
        }
    }
    bool ok = os_write_file(path, data, size);
    if (!ok)
        builder_printf(error, "Could not write %s\n", path);
    free(data);
    return ok;
}

static bool macho_reloc_is_direct_address(u32 type)
{
    return type == ARM64_RELOC_PAGE21 || type == ARM64_RELOC_PAGEOFF12;
}

// Writes the assembly file of stand-ins for a patch: one for every name the patch's objects address directly but
// none of them defines. A variable's stand-in is a placeholder, and every reference to it is re-aimed at the real
// variable after loading. A function's stand-in jumps to the real function through a pointer filled in after
// loading, which is what calls to it use; places that take the function's address are re-aimed like a variable.
// Returns false if no stand-in is needed. Called with the program's symbol table locked.
static bool macho_write_stand_ins(u32 module, const Patch_Unit *units, u32 unit_count, const char *path)
{
    Symbol_Table defined = {}, written = {};
    Builder text = {};
    for (int pass = 0; pass < 2; pass++)
        for (u32 u = 0; u < unit_count; u++)
        {
            u8 *data;
            size_t size;
            Macho object;
            if (!os_read_file(units[u].object, &data, &size))
                continue;
            if (!macho_open(&object, (const mach_header_64 *)data, false, 0))
            {
                free(data);
                continue;
            }
            for (u32 i = 0; i < object.symbol_count && pass == 0; i++)
            {
                const struct nlist_64 *symbol = &object.symbols[i];
                if (!(symbol->n_type & N_STAB) && (symbol->n_type & N_TYPE) == N_SECT && macho_symbol_is_global(symbol))
                    symbol_add(&defined, 0, str_copy(object.strings + symbol->n_un.n_strx), SYMBOL_CONST, 0);
            }
            for (u32 s = 0; s < object.sections.count && pass == 1; s++)
            {
                const Macho_Section *section = &object.sections[s];
                const relocation_info *relocs = (const relocation_info *)(data + section->reloc_offset);
                for (u32 r = 0; r < section->reloc_count; r++)
                {
                    const relocation_info *reloc = &relocs[r];
                    if (!reloc->r_extern || reloc->r_symbolnum >= object.symbol_count || !macho_reloc_is_direct_address(reloc->r_type))
                        continue;
                    const struct nlist_64 *symbol = &object.symbols[reloc->r_symbolnum];
                    const char *name = object.strings + symbol->n_un.n_strx;
                    if ((symbol->n_type & N_TYPE) != N_UNDF || symbol_find(&defined, 0, name) || symbol_find(&written, 0, name))
                        continue;
                    // A name the program does not have either is left for the linker to report.
                    Symbol *known = program_find_global(module, name);
                    if (!known)
                        continue;
                    symbol_add(&written, 0, str_copy(name), SYMBOL_CONST, 0);
                    if (known->kind == SYMBOL_FUNCTION)
                        builder_printf(&text,
                                       "    .section __TEXT,%s,regular,pure_instructions\n    .p2align 2\n    .private_extern \"%s\"\n    .globl \"%s\"\n\"%s\":\n"
                                       "    adrp x16, \"%s%s\"@PAGE\n    ldr x16, [x16, \"%s%s\"@PAGEOFF]\n    br x16\n"
                                       "    .section __DATA,%s\n    .p2align 3\n\"%s%s\":\n    .quad 0\n",
                                       MACHO_STAND_IN_CODE, name, name, name, MACHO_STAND_IN_POINTER, name, MACHO_STAND_IN_POINTER, name,
                                       MACHO_STAND_IN_DATA, MACHO_STAND_IN_POINTER, name);
                    else
                        builder_printf(&text, "    .section __DATA,%s\n    .p2align 3\n    .private_extern \"%s\"\n    .globl \"%s\"\n\"%s\":\n    .quad 0\n",
                                       MACHO_STAND_IN_DATA, name, name, name);
                }
            }
            array_free(&object.sections);
            free(data);
        }
    bool any = text.count > 0;
    if (any)
        os_write_file(path, builder_text(&text), text.count);
    builder_free(&text);
    symbol_table_free(&defined);
    symbol_table_free(&written);
    return any;
}

// The command that links patch objects into a library. Flags that pick the target system are taken over from the
// compile command so the linker does not complain about a mismatch.
static void platform_link_command(const Command *command, u32 module, const Patch_Unit *units, u32 unit_count, const char *library, Array<char *> *out)
{
    array_push(out, command->arguments.data[0]);
    for (u32 i = 1; i < command->arguments.count; i++)
    {
        char *argument = command->arguments.data[i];
        bool takes_value = str_eq(argument, "-isysroot") || str_eq(argument, "-arch") || str_eq(argument, "-target");
        if (takes_value && i + 1 < command->arguments.count)
        {
            array_push(out, argument);
            array_push(out, command->arguments.data[++i]);
        }
        else if (str_starts(argument, "-mmacosx-version-min=") || str_starts(argument, "--target=") || str_starts(argument, "-stdlib="))
            array_push(out, argument);
    }
    array_push(out, str_copy("-dynamiclib"));
    array_push(out, str_copy("-undefined"));
    array_push(out, str_copy("dynamic_lookup"));
    array_push(out, str_copy("-o"));
    array_push(out, str_copy(library));
    for (u32 i = 0; i < unit_count; i++)
        array_push(out, str_copy(units[i].object));
    char *stand_ins = str_printf("%s.stubs.s", library);
    if (macho_write_stand_ins(module, units, unit_count, stand_ins))
        array_push(out, stand_ins);
    else
        free(stand_ins);
    array_push(out, (char *)nullptr);
}

struct Macho_Atom
{
    u64 address;
    u32 symbol;
};

static int macho_atom_compare(const void *a, const void *b)
{
    u64 first = ((const Macho_Atom *)a)->address, second = ((const Macho_Atom *)b)->address;
    return first < second ? -1 : first > second;
}

// Where a location inside an object file ended up in the loaded patch. The linker is free to move each named
// piece of an object, so the location is found through the nearest name before it. Returns 0 if it cannot tell.
static u64 macho_loaded_address(const Macho *object, const Array<Macho_Atom> *atoms, Symbol_Table *patch, i32 unit, u64 object_address)
{
    u32 low = 0, high = atoms->count;
    while (low < high)
    {
        u32 middle = (low + high) / 2;
        if (atoms->data[middle].address <= object_address)
            low = middle + 1;
        else
            high = middle;
    }
    while (low > 0)
    {
        const Macho_Atom *atom = &atoms->data[--low];
        const struct nlist_64 *symbol = &object->symbols[atom->symbol];
        const Macho_Section *section = &object->sections.data[symbol->n_sect - 1u];
        if (object_address >= section->address + section->size)
            return 0;
        const char *name = object->strings + symbol->n_un.n_strx;
        Symbol *loaded = symbol_find(patch, macho_symbol_is_global(symbol) ? UNIT_GLOBAL : unit, name);
        if (loaded)
            return loaded->address + (object_address - atom->address);
        if (low > 0 && atoms->data[low - 1].address != atom->address)
            return 0;
    }
    return 0;
}

enum Macho_Reference_Kind : u8
{
    MACHO_REFERENCE_PAGE,    // The instruction that computes the page of an address.
    MACHO_REFERENCE_OFFSET,  // The instruction after it, which adds the low 12 bits.
    MACHO_REFERENCE_POINTER, // An 8-byte address stored in data.
};

// One place in a loaded patch that refers to a variable.
struct Macho_Reference
{
    u64 site;
    u64 target;
    u32 symbol;
    const char *name;
    Macho_Reference_Kind kind;
    bool through_pointer; // Reaches the variable by loading its address from a pointer slot.
};

// Makes one object's code and data inside a loaded patch use the program's existing variables.
static bool macho_fix_object(u32 module, const Patch_Unit *unit, Symbol_Table *patch, Array<Code_Write> *code, Builder *error)
{
    u8 *data;
    size_t size;
    Macho object;
    if (!os_read_file(unit->object, &data, &size) || !macho_open(&object, (const mach_header_64 *)data, false, 0))
    {
        builder_printf(error, "Could not read %s\n", unit->object);
        return false;
    }

    Array<Macho_Atom> atoms = {};
    for (u32 i = 0; i < object.symbol_count; i++)
    {
        const struct nlist_64 *symbol = &object.symbols[i];
        if ((symbol->n_type & N_STAB) || (symbol->n_type & N_TYPE) != N_SECT)
            continue;
        if (macho_name_is_private(object.strings + symbol->n_un.n_strx) || symbol->n_sect == 0 || symbol->n_sect > object.sections.count)
            continue;
        array_push(&atoms, Macho_Atom{symbol->n_value, i});
    }
    qsort(atoms.data, atoms.count, sizeof(Macho_Atom), macho_atom_compare);

    // Decides, for a symbol an instruction refers to, which existing instance it must use. Returns nullptr when
    // the patch's own copy is the right one: new variables, read-only data and functions defined here.
    auto existing = [&](const struct nlist_64 *symbol, bool through_pointer) -> Symbol * {
        const char *name = object.strings + symbol->n_un.n_strx;
        bool global = macho_symbol_is_global(symbol);
        if ((symbol->n_type & N_TYPE) == N_SECT)
        {
            if (macho_section_kind(&object.sections[symbol->n_sect - 1u]) != SYMBOL_MUTABLE)
                return nullptr;
            Symbol *known = program_find(module, unit->unit, global, name);
            return known && known->kind == SYMBOL_MUTABLE ? known : nullptr;
        }
        // Defined in another file.
        Symbol *known = program_find_global(module, name);
        if (!through_pointer)
        {
            // Addressed directly. If another file of this patch defines it, the address is that copy's, which is
            // right for everything but a variable the program already has. Otherwise the address is a stand-in's.
            Symbol *own = symbol_find(patch, UNIT_GLOBAL, name);
            if (own)
                return own->kind == SYMBOL_MUTABLE && known && known->kind == SYMBOL_MUTABLE ? known : nullptr;
            return known;
        }
        // Through a pointer slot. Only variables and functions need re-aiming: the slot may have been bound to a
        // copy inside this same patch.
        return known && known->kind != SYMBOL_CONST ? known : nullptr;
    };

    // Collect every place that refers to a variable which must keep its existing instance.
    Array<Macho_Reference> references = {};
    for (u32 s = 0; s < object.sections.count; s++)
    {
        const Macho_Section *section = &object.sections[s];
        if ((section->flags & S_ATTR_DEBUG) || str_eq(section->segment, "__DWARF") || str_eq(section->segment, "__LD") ||
            str_eq(section->name, "__eh_frame") || macho_section_is_thread_local(section))
            continue;
        bool is_code = macho_section_kind(section) == SYMBOL_FUNCTION;
        const relocation_info *relocs = (const relocation_info *)(data + section->reloc_offset);
        i64 addend = 0;
        for (u32 r = 0; r < section->reloc_count; r++)
        {
            const relocation_info *reloc = &relocs[r];
            if (reloc->r_type == ARM64_RELOC_ADDEND)
            {
                addend = ((i64)reloc->r_symbolnum << 40) >> 40;
                continue;
            }
            i64 this_addend = addend;
            addend = 0;
            if (!reloc->r_extern || reloc->r_symbolnum >= object.symbol_count)
                continue;
            u32 type = reloc->r_type;
            Macho_Reference reference = {};
            reference.symbol = reloc->r_symbolnum;
            reference.through_pointer = type == ARM64_RELOC_GOT_LOAD_PAGE21 || type == ARM64_RELOC_GOT_LOAD_PAGEOFF12 ||
                                        type == ARM64_RELOC_TLVP_LOAD_PAGE21 || type == ARM64_RELOC_TLVP_LOAD_PAGEOFF12;
            if (type == ARM64_RELOC_PAGE21 || type == ARM64_RELOC_GOT_LOAD_PAGE21 || type == ARM64_RELOC_TLVP_LOAD_PAGE21)
                reference.kind = MACHO_REFERENCE_PAGE;
            else if (type == ARM64_RELOC_PAGEOFF12 || type == ARM64_RELOC_GOT_LOAD_PAGEOFF12 || type == ARM64_RELOC_TLVP_LOAD_PAGEOFF12)
                reference.kind = MACHO_REFERENCE_OFFSET;
            else if (type == ARM64_RELOC_UNSIGNED && reloc->r_length == 3 && !reloc->r_pcrel)
                reference.kind = MACHO_REFERENCE_POINTER;
            else
                continue;
            if ((reference.kind != MACHO_REFERENCE_POINTER) != is_code)
                continue;
            Symbol *known = existing(&object.symbols[reloc->r_symbolnum], reference.through_pointer);
            if (!known)
                continue;
            reference.site = macho_loaded_address(&object, &atoms, patch, unit->unit, section->address + (u64)reloc->r_address);
            if (!reference.site)
                continue;
            reference.target = symbol_address(known) + (u64)this_addend;
            reference.name = known->name;
            array_push(&references, reference);
        }
    }

    // A reference through a pointer slot is a page instruction plus a 64-bit load of the slot, unless the linker
    // found the variable inside the patch and turned the load into a plain add. Find out which, per symbol, and
    // where each symbol's slot is.
    u64 *slot_page = (u64 *)mem_alloc(sizeof(u64) * (object.symbol_count + 1));
    bool *uses_slot = (bool *)mem_alloc(sizeof(bool) * (object.symbol_count + 1));
    for (u32 i = 0; i < references.count; i++)
    {
        const Macho_Reference *reference = &references[i];
        if (!reference->through_pointer)
            continue;
        u32 instruction = *(const u32 *)reference->site;
        if (reference->kind == MACHO_REFERENCE_PAGE && arm64_is_adrp(instruction))
            slot_page[reference->symbol] = arm64_adrp_page(reference->site, instruction);
        if (reference->kind == MACHO_REFERENCE_OFFSET && arm64_is_load_store(instruction))
            uses_slot[reference->symbol] = true;
    }

    bool ok = true;
    for (u32 i = 0; i < references.count && ok; i++)
    {
        const Macho_Reference *reference = &references[i];
        if (reference->kind == MACHO_REFERENCE_POINTER)
        {
            ok = os_write_data(reference->site, &reference->target, 8);
            continue;
        }
        u32 instruction = *(const u32 *)reference->site;
        if (reference->through_pointer && uses_slot[reference->symbol])
        {
            // The instructions stay; the slot they load gets the existing instance's address.
            if (reference->kind == MACHO_REFERENCE_OFFSET && arm64_is_load_store(instruction) && slot_page[reference->symbol])
            {
                u64 slot = slot_page[reference->symbol] + arm64_load_store_offset(instruction);
                ok = os_write_data(slot, &reference->target, 8);
            }
            continue;
        }
        if (reference->kind == MACHO_REFERENCE_PAGE)
        {
            if (!arm64_is_adrp(instruction))
                continue;
            if (!arm64_set_adrp(reference->site, &instruction, reference->target))
            {
                builder_printf(error, "The patch was loaded too far from %s to reach it\n", reference->name);
                ok = false;
                continue;
            }
        }
        else if (!arm64_set_page_offset(&instruction, reference->target))
            continue;
        Code_Write write = {reference->site, 4, {}};
        memcpy(write.bytes, &instruction, 4);
        array_push(code, write);
    }
    free(slot_page);
    free(uses_slot);
    array_free(&references);
    array_free(&atoms);
    array_free(&object.sections);
    free(data);
    return ok;
}

// Loads a patch library for `module` and connects it to the running program. On success `image` lists what the
// patch defines, with units numbered as in `units`.
static bool platform_apply_patch(u32 module, const char *library, const Patch_Unit *units, u32 unit_count, Image *image, Builder *error)
{
    if (!os_load_library(library, error))
        return false;
    const mach_header_64 *header = nullptr;
    i64 slide = 0;
    for (u32 i = _dyld_image_count(); i-- > 0 && !header;)
    {
        char *name = os_real_path(_dyld_get_image_name(i));
        if (str_eq(name, library))
        {
            header = (const mach_header_64 *)_dyld_get_image_header(i);
            slide = _dyld_get_image_vmaddr_slide(i);
        }
        free(name);
    }
    Macho loaded;
    if (!header || !macho_open(&loaded, header, true, slide))
    {
        builder_printf(error, "Could not find %s after loading it\n", library);
        return false;
    }
    macho_read_image(&loaded, image);

    // The patch's debug map names the object files; turn those into the caller's unit numbers.
    i32 *unit_of = (i32 *)mem_alloc(sizeof(i32) * (image->units.count + 1));
    for (u32 i = 0; i < image->units.count; i++)
    {
        unit_of[i] = -1;
        for (u32 u = 0; u < unit_count; u++)
            if (str_eq(image->units[i].object, units[u].object))
                unit_of[i] = units[u].unit;
    }
    Symbol_Table patch = {};
    for (u32 i = 0; i < image->symbols.count; i++)
    {
        Image_Symbol *symbol = &image->symbols[i];
        if (symbol->unit >= 0)
            symbol->unit = unit_of[symbol->unit];
        if (symbol->global || symbol->unit >= 0)
            symbol_add(&patch, symbol->global ? UNIT_GLOBAL : symbol->unit, symbol->name, symbol->kind, symbol->address);
    }
    free(unit_of);

    // Pointer slots: every symbol the patch takes from outside goes through one. The loader has filled in those
    // it could find; the program's own symbols are filled in here, exported or not.
    bool ok = true;
    for (u32 s = 0; s < loaded.sections.count; s++)
    {
        const Macho_Section *section = &loaded.sections[s];
        u32 type = section->flags & SECTION_TYPE;
        if (type != S_NON_LAZY_SYMBOL_POINTERS && type != S_LAZY_SYMBOL_POINTERS)
            continue;
        for (u32 i = 0; i < section->size / 8 && section->first_indirect + i < loaded.indirect_count; i++)
        {
            u32 index = loaded.indirect[section->first_indirect + i];
            if ((index & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS)) || index >= loaded.symbol_count)
                continue;
            const char *name = loaded.strings + loaded.symbols[index].n_un.n_strx;
            u64 slot = section->address + (u64)slide + i * 8ull;
            Symbol *known = program_find_global(module, name);
            Symbol *own = symbol_find(&patch, UNIT_GLOBAL, name);
            if (known && !(own && own->kind == SYMBOL_CONST))
            {
                u64 address = symbol_address(known);
                ok = os_write_data(slot, &address, 8) && ok;
            }
            else if (!own && *(const u64 *)slot == 0)
            {
                builder_printf(error, "Undefined symbol %s\n", name);
                ok = false;
            }
        }
    }

    // The stand-ins for functions jump through a pointer, which gets the real function's address here.
    size_t prefix = strlen(MACHO_STAND_IN_POINTER);
    for (u32 i = 0; i < loaded.symbol_count && ok; i++)
    {
        const struct nlist_64 *symbol = &loaded.symbols[i];
        const char *name = loaded.strings + symbol->n_un.n_strx;
        if ((symbol->n_type & N_STAB) || (symbol->n_type & N_TYPE) != N_SECT || strncmp(name, MACHO_STAND_IN_POINTER, prefix) != 0)
            continue;
        Symbol *known = program_find_global(module, name + prefix);
        u64 address = known ? symbol_address(known) : 0;
        ok = known && os_write_data(symbol->n_value + (u64)slide, &address, 8);
    }

    Array<Code_Write> code = {};
    for (u32 u = 0; u < unit_count && ok; u++)
        ok = macho_fix_object(module, &units[u], &patch, &code, error);
    if (ok && !os_write_code(code.data, code.count))
    {
        builder_add(error, "Could not write into the patch's code\n");
        ok = false;
    }
    array_free(&code);
    symbol_table_free(&patch);
    array_free(&loaded.sections);
    return ok;
}
