// Windows: reading the program's functions and variables from its PDB, linking patch objects into a DLL, and making
// a loaded patch use the running program's functions and variables.
//
// How a patch is put together here:
//   - Every section of a freshly compiled object gets one more symbol with a name nothing else has: a marker.
//     Once the patch is linked and loaded, the markers tell where each section of each object ended up.
//   - The patch is linked against no library at all. Whatever its objects need from outside is defined by a small
//     generated object, the stub: per symbol, a jump through an 8-byte slot. The linker is then always satisfied,
//     and the patch does not bring a second copy of the C runtime.
//   - After loading, each object's relocations are walked. A reference to something the program already has is
//     re-aimed at the program's instance. Anything else is looked for in the DLLs the program uses and is reached
//     through the stub's slot.
//
// Names: a symbol the whole program sees goes by its decorated name ("?update@@YAXH@Z"), which is what objects and
// the PDB's public symbols both use. A file-local symbol has no decorated name in the PDB, only the name written in
// the source, so file-local symbols go by that, with the enclosing function in front for a static inside a function
// ("update`counter").

static const char *PLATFORM_LIBRARY_SUFFIX = ".dll";
static const char *PLATFORM_OBJECT_SUFFIX = ".obj";

// A patch gets the C runtime's helper functions from the program. Two of them are easy for a program not to have
// until an edit needs them: the code behind a static variable inside a function that is initialized when first
// reached, and atexit, which such a variable's destructor is registered with. This puts both into every program
// that links hotsplice.
#ifdef _MSC_VER
#pragma comment(linker, "/include:_Init_thread_header")
#pragma comment(linker, "/include:atexit")
#endif

#include <psapi.h>

static u16 read_u16(const u8 *at)
{
    u16 value;
    memcpy(&value, at, 2);
    return value;
}

static u32 read_u32(const u8 *at)
{
    u32 value;
    memcpy(&value, at, 4);
    return value;
}

// Storage for names: blocks that are filled front to back and freed all at once, or never.
struct Pe_Names
{
    Array<char *> blocks;
    size_t used;
    size_t size;
};

static const char *pe_keep(Pe_Names *names, const char *text)
{
    size_t length = strlen(text) + 1;
    if (!names->blocks.count || names->used + length > names->size)
    {
        names->size = length > 65536 ? length : 65536;
        names->used = 0;
        array_push(&names->blocks, (char *)mem_alloc(names->size));
    }
    char *copy = names->blocks[names->blocks.count - 1] + names->used;
    memcpy(copy, text, length);
    names->used += length;
    return copy;
}

static void pe_names_free(Pe_Names *names)
{
    for (u32 i = 0; i < names->blocks.count; i++)
        free(names->blocks[i]);
    array_free(&names->blocks);
    *names = {};
}

// `path` with the extension of its file name replaced.
static char *pe_with_suffix(const char *path, const char *suffix)
{
    size_t length = strlen(path);
    for (size_t i = length; i > 0 && !path_is_separator(path[i - 1]); i--)
        if (path[i - 1] == '.')
        {
            length = i - 1;
            break;
        }
    return str_printf("%.*s%s", (int)length, path, suffix);
}

// --- Images the loader has mapped: the program and its patches ---

struct Pe_Image
{
    u64 base;
    u64 size;
    const IMAGE_NT_HEADERS64 *headers;
    const IMAGE_SECTION_HEADER *sections;
    u32 section_count;
    // Where the starting values of the image's thread-local variables are. Each thread gets a copy of this block,
    // and a thread-local variable is reached by its offset into it. Both 0 if the image has none, as in a patch.
    u64 tls_start, tls_end;
};

// One module of the running program: the executable, or a DLL of the project that was loaded with it.
struct Pe_Module
{
    Pe_Image image;
    u64 lowest_patch; // Where the lowest patch for it so far was loaded.
};

static Array<Pe_Module> pe_modules; // The executable is first.
static Pe_Names pe_names;           // Names of the program's and the patches' symbols. Never freed.
static Array<Command> pe_commands;  // The compile commands recorded in the modules' PDBs.
static char *pe_program_pdb;        // The executable's PDB.

static bool pe_image_open(Pe_Image *image, void *module)
{
    *image = {};
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)module;
    if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    const IMAGE_NT_HEADERS64 *headers = (const IMAGE_NT_HEADERS64 *)((const u8 *)module + dos->e_lfanew);
    if (headers->Signature != IMAGE_NT_SIGNATURE || headers->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return false;
    image->base = (u64)module;
    image->size = headers->OptionalHeader.SizeOfImage;
    image->headers = headers;
    image->sections = IMAGE_FIRST_SECTION(headers);
    image->section_count = headers->FileHeader.NumberOfSections;
    const IMAGE_DATA_DIRECTORY *directory = &headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (directory->VirtualAddress && directory->Size >= sizeof(IMAGE_TLS_DIRECTORY64))
    {
        const IMAGE_TLS_DIRECTORY64 *tls = (const IMAGE_TLS_DIRECTORY64 *)(image->base + directory->VirtualAddress);
        image->tls_start = tls->StartAddressOfRawData;
        image->tls_end = tls->EndAddressOfRawData;
    }
    return true;
}

// A PDB names a place as a section number, counted from 1, and an offset into it. Returns 0 for no such place.
static u64 pe_image_address(const Pe_Image *image, u32 section, u32 offset)
{
    if (!section || section > image->section_count)
        return 0;
    return image->base + image->sections[section - 1].VirtualAddress + offset;
}

static Symbol_Kind pe_section_kind(u32 characteristics)
{
    if (characteristics & IMAGE_SCN_MEM_EXECUTE)
        return SYMBOL_FUNCTION;
    return (characteristics & IMAGE_SCN_MEM_WRITE) ? SYMBOL_MUTABLE : SYMBOL_CONST;
}

// What is at an address of a loaded image. The linker may keep the thread-local variables' starting values among
// the read-only data; they are variables all the same.
static Symbol_Kind pe_image_kind(const Pe_Image *image, u32 section, u64 address)
{
    if (address >= image->tls_start && address < image->tls_end)
        return SYMBOL_MUTABLE;
    return pe_section_kind(image->sections[section - 1].Characteristics);
}

// Finds the note the linker left in the image about its PDB: 16 bytes that identify the PDB, a count of how often
// the linker has updated that PDB (4 bytes, right after), and the path.
static bool pe_image_pdb(const Pe_Image *image, const u8 **guid, const char **path)
{
    const IMAGE_DATA_DIRECTORY *directory = &image->headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    const IMAGE_DEBUG_DIRECTORY *entries = (const IMAGE_DEBUG_DIRECTORY *)(image->base + directory->VirtualAddress);
    for (u32 i = 0; i < directory->Size / sizeof(IMAGE_DEBUG_DIRECTORY); i++)
    {
        if (entries[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW || entries[i].SizeOfData < 25 || !entries[i].AddressOfRawData)
            continue;
        const u8 *record = (const u8 *)(image->base + entries[i].AddressOfRawData);
        if (memcmp(record, "RSDS", 4) != 0)
            continue;
        *guid = record + 4;
        *path = (const char *)record + 24;
        return true;
    }
    return false;
}

// Notes the names the image exports, which are the ones other modules can use.
static void pe_image_exports(const Pe_Image *image, Symbol_Table *names)
{
    const IMAGE_DATA_DIRECTORY *directory = &image->headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!directory->VirtualAddress || directory->Size < sizeof(IMAGE_EXPORT_DIRECTORY))
        return;
    const IMAGE_EXPORT_DIRECTORY *exports = (const IMAGE_EXPORT_DIRECTORY *)(image->base + directory->VirtualAddress);
    const u32 *name_offsets = (const u32 *)(image->base + exports->AddressOfNames);
    for (u32 i = 0; i < exports->NumberOfNames; i++)
        symbol_add(names, 0, (const char *)(image->base + name_offsets[i]), SYMBOL_CONST, 0);
}

// --- Reading a PDB ---
//
// A PDB is a small file system. The file is cut into blocks of one size, and a directory says which blocks, in
// which order, make up each numbered stream. Stream 1 identifies the PDB, stream 3 lists the object files that
// went into the image, and each object file has a stream of its own with its symbols. Stream 4 holds numbered
// records that the symbols refer to; hotsplice reads the ones that say how an object file was compiled.

struct Pdb
{
    HANDLE file;
    HANDLE mapping;
    const u8 *data;
    u64 size;
    u32 block_size;
    u32 *directory; // Number of streams, the size of each, then the block numbers of each.
    u32 stream_count;
    const u32 **stream_blocks;
    u8 *ids; // Stream 4, once pdb_read_ids() has run.
    u32 first_id;
    Array<u32> id_offsets; // Where each of its records starts.
};

static void pdb_close(Pdb *pdb)
{
    if (pdb->data)
        UnmapViewOfFile(pdb->data);
    if (pdb->mapping)
        CloseHandle(pdb->mapping);
    if (pdb->file && pdb->file != INVALID_HANDLE_VALUE)
        CloseHandle(pdb->file);
    free(pdb->directory);
    free(pdb->stream_blocks);
    free(pdb->ids);
    array_free(&pdb->id_offsets);
    *pdb = {};
}

static bool pdb_read_directory(Pdb *pdb)
{
    static const char magic[] = "Microsoft C/C++ MSF 7.00\r\n\x1a"
                                "DS\0\0";
    if (pdb->size < 56 || memcmp(pdb->data, magic, 32) != 0)
        return false;
    pdb->block_size = read_u32(pdb->data + 32);
    u32 directory_bytes = read_u32(pdb->data + 44);
    u64 map = (u64)read_u32(pdb->data + 52) * pdb->block_size; // A list of the blocks the directory itself is in.
    if (pdb->block_size < 512 || (pdb->block_size & (pdb->block_size - 1)))
        return false;
    u32 directory_blocks = (u32)(((u64)directory_bytes + pdb->block_size - 1) / pdb->block_size);
    if (map + (u64)directory_blocks * 4 > pdb->size)
        return false;
    pdb->directory = (u32 *)mem_alloc((size_t)directory_blocks * pdb->block_size + 4);
    for (u32 i = 0; i < directory_blocks; i++)
    {
        u64 block = (u64)read_u32(pdb->data + map + (u64)i * 4) * pdb->block_size;
        if (block + pdb->block_size > pdb->size)
            return false;
        memcpy((u8 *)pdb->directory + (size_t)i * pdb->block_size, pdb->data + block, pdb->block_size);
    }
    u32 words = directory_bytes / 4;
    pdb->stream_count = pdb->directory[0];
    if (!words || pdb->stream_count >= words)
        return false;
    pdb->stream_blocks = (const u32 **)mem_alloc(sizeof(u32 *) * pdb->stream_count);
    u64 at = 1 + (u64)pdb->stream_count;
    for (u32 i = 0; i < pdb->stream_count; i++)
    {
        u32 size = pdb->directory[1 + i];
        u64 blocks = size == 0xffffffff ? 0 : ((u64)size + pdb->block_size - 1) / pdb->block_size;
        if (at + blocks > words)
            return false;
        pdb->stream_blocks[i] = pdb->directory + at;
        at += blocks;
    }
    return true;
}

static bool pdb_open(Pdb *pdb, const char *path)
{
    *pdb = {};
    pdb->file = os_open_for_reading(path);
    LARGE_INTEGER size;
    if (pdb->file == INVALID_HANDLE_VALUE || !GetFileSizeEx(pdb->file, &size))
    {
        pdb_close(pdb);
        return false;
    }
    // Mapped rather than read: a large program's PDB runs to gigabytes, and only some streams are wanted.
    pdb->size = (u64)size.QuadPart;
    pdb->mapping = CreateFileMappingW(pdb->file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    pdb->data = pdb->mapping ? (const u8 *)MapViewOfFile(pdb->mapping, FILE_MAP_READ, 0, 0, 0) : nullptr;
    if (!pdb->data || !pdb_read_directory(pdb))
    {
        pdb_close(pdb);
        return false;
    }
    return true;
}

// A copy of one stream in one piece, with a few zero bytes after it. nullptr if there is no such stream.
static u8 *pdb_stream(const Pdb *pdb, u32 index, u32 *size)
{
    *size = 0;
    if (index >= pdb->stream_count || pdb->directory[1 + index] == 0xffffffff)
        return nullptr;
    u32 length = pdb->directory[1 + index];
    u8 *stream = (u8 *)mem_alloc((size_t)length + 8);
    for (u32 done = 0, i = 0; done < length; i++)
    {
        u64 block = (u64)pdb->stream_blocks[index][i] * pdb->block_size;
        u32 part = length - done < pdb->block_size ? length - done : pdb->block_size;
        if (block + part > pdb->size)
        {
            free(stream);
            return nullptr;
        }
        memcpy(stream + done, pdb->data + block, part);
        done += part;
    }
    *size = length;
    return stream;
}

// Whether the PDB was written by the same run of the linker as the image with this identifier.
static bool pdb_matches(const Pdb *pdb, const u8 *guid)
{
    u32 size;
    u8 *info = pdb_stream(pdb, 1, &size);
    bool same = info && size >= 28 && memcmp(info + 12, guid, 16) == 0;
    free(info);
    return same;
}

enum
{
    PDB_ID_BUILD = 0x1603,   // How an object file was compiled: the numbers of five strings.
    PDB_ID_STRINGS = 0x1604, // A list of strings.
    PDB_ID_STRING = 0x1605,
};

// Reads the numbered records, so pdb_id() can find them.
static void pdb_read_ids(Pdb *pdb)
{
    u32 size;
    pdb->ids = pdb_stream(pdb, 4, &size);
    if (!pdb->ids || size < 56)
        return;
    u32 at = read_u32(pdb->ids + 4), end = at + read_u32(pdb->ids + 16);
    pdb->first_id = read_u32(pdb->ids + 8);
    if (end > size)
        end = size;
    while (at + 4 <= end)
    {
        u32 length = read_u16(pdb->ids + at);
        if (length < 2 || at + 2 + length > end)
            break;
        array_push(&pdb->id_offsets, at);
        at += 2 + length;
    }
}

// The fields of the record with this number, or nullptr if there is none of the wanted kind.
static const u8 *pdb_id(const Pdb *pdb, u32 id, u32 kind)
{
    if (id < pdb->first_id || id - pdb->first_id >= pdb->id_offsets.count)
        return nullptr;
    const u8 *record = pdb->ids + pdb->id_offsets.data[id - pdb->first_id];
    return read_u16(record + 2) == kind ? record + 4 : nullptr;
}

// Appends the string with this number. A long string is stored as a list of earlier parts and its last part.
static void pdb_id_string(const Pdb *pdb, u32 id, Builder *out)
{
    const u8 *string = pdb_id(pdb, id, PDB_ID_STRING);
    if (!string)
        return;
    const u8 *parts = pdb_id(pdb, read_u32(string), PDB_ID_STRINGS);
    for (u32 i = 0; parts && i < read_u32(parts); i++)
        pdb_id_string(pdb, read_u32(parts + 4 + i * 4), out);
    builder_add(out, (const char *)string + 4);
}

// One object file that went into the image.
struct Pdb_Module
{
    const char *object;  // As the linker was given it. For an object out of a library: its name inside the library.
    const char *library; // The library, or the object again.
    u32 stream;          // The stream with its symbols, 0xffff if it has none.
    u32 symbol_bytes;
    // How the compiler was run, as MSVC and MASM record it. All nullptr when there is no such record.
    const char *folder;
    const char *compiler;
    const char *arguments; // Without the source file, the object file and the debug database.
    const char *source;
    const char *database; // Where the compiler kept the object's debug information, if not in the object.
};

// Lists the object files. `record_stream` receives the number of the stream holding the public symbols.
static void pdb_read_modules(const Pdb *pdb, Pe_Names *names, Array<Pdb_Module> *modules, u32 *record_stream)
{
    u32 size;
    u8 *list = pdb_stream(pdb, 3, &size);
    *record_stream = 0xffff;
    if (!list || size < 64)
    {
        free(list);
        return;
    }
    *record_stream = read_u16(list + 20);
    u32 end = 64 + read_u32(list + 24);
    if (end > size)
        end = size;
    // Each entry is 64 bytes of numbers, then the two names, then padding to a multiple of 4.
    for (u32 at = 64; at + 66 <= end;)
    {
        const char *object = (const char *)list + at + 64;
        const char *library = object + strlen(object) + 1;
        Pdb_Module *module = array_add(modules);
        module->stream = read_u16(list + at + 34);
        module->symbol_bytes = read_u32(list + at + 36);
        module->object = pe_keep(names, object);
        module->library = pe_keep(names, library);
        at = ((u32)((const u8 *)library - list) + (u32)strlen(library) + 1 + 3) & ~3u;
    }
    free(list);
}

// The kinds of symbol record hotsplice reads. A record is its length, its kind, and then fields that depend on the kind.
enum
{
    CV_END = 0x0006,
    CV_THUNK32 = 0x1102,
    CV_BLOCK32 = 0x1103,
    CV_WITH32 = 0x1104,
    CV_LDATA32 = 0x110c,
    CV_PUB32 = 0x110e,
    CV_LPROC32 = 0x110f,
    CV_GPROC32 = 0x1110,
    CV_LTHREAD32 = 0x1112,
    CV_GMANPROC = 0x112a,
    CV_LMANPROC = 0x112b,
    CV_SEPCODE = 0x1132,
    CV_ENVBLOCK = 0x113d,
    CV_BUILDINFO = 0x114c,
    CV_LPROC32_ID = 0x1146,
    CV_GPROC32_ID = 0x1147,
    CV_INLINESITE = 0x114d,
    CV_INLINESITE_END = 0x114e,
    CV_PROC_ID_END = 0x114f,
    CV_LPROC32_DPC = 0x1155,
    CV_LPROC32_DPC_ID = 0x1156,
    CV_INLINESITE2 = 0x115d,
};

// Reads one object file's symbols: how it was compiled, and its file-local functions and variables, which are
// added to `symbols` with the given unit number. `owner` is the number of the program's module the image is.
static void pdb_read_module(const Pdb *pdb, const Pe_Image *image, Pe_Names *names, Pdb_Module *module, u32 owner, i32 unit,
                            Array<Image_Symbol> *symbols)
{
    u32 size;
    u8 *stream = pdb_stream(pdb, module->stream, &size);
    if (!stream)
        return;
    u32 end = module->symbol_bytes < size ? module->symbol_bytes : size;

    // Functions, blocks and inlined calls open a scope that a later record closes. The function a variable sits
    // in becomes part of the variable's name.
    const char *scopes[64];
    u32 depth = 0;
    Symbol_Table seen = {}; // Counts how often each name came up, to tell two of the same name apart.
    Builder text = {};
    for (u32 at = 4; at + 4 <= end;)
    {
        u32 length = read_u16(stream + at), kind = read_u16(stream + at + 2);
        if (length < 2 || at + 2 + length > end)
            break;
        const u8 *record = stream + at;
        at += 2 + length;

        const char *name = nullptr, *function = nullptr;
        u32 section = 0, offset = 0;
        bool is_function = false;
        switch (kind)
        {
        case CV_LPROC32:
        case CV_LPROC32_ID:
        case CV_LPROC32_DPC:
        case CV_LPROC32_DPC_ID:
            offset = read_u32(record + 32);
            section = read_u16(record + 36);
            name = (const char *)record + 39;
            is_function = true;
            function = name;
            break;
        case CV_GPROC32:
        case CV_GPROC32_ID:
            function = (const char *)record + 39;
            break;
        case CV_LDATA32:
        case CV_LTHREAD32:
            offset = read_u32(record + 8);
            section = read_u16(record + 12);
            name = (const char *)record + 14;
            break;
        case CV_BUILDINFO: {
            // The compiler's record of its own run: folder, compiler, source file, PDB and arguments.
            const u8 *build = pdb_id(pdb, read_u32(record + 4), PDB_ID_BUILD);
            const char **fields[] = {&module->folder, &module->compiler, &module->source, &module->database, &module->arguments};
            for (u32 i = 0; build && i < read_u16(build) && i < 5; i++)
            {
                text.count = 0;
                builder_add(&text, "");
                pdb_id_string(pdb, read_u32(build + 2 + i * 4), &text);
                if (text.count)
                    *fields[i] = pe_keep(names, text.data);
            }
            break;
        }
        case CV_ENVBLOCK:
            // The assembler's and the linker's record: pairs of name and value.
            for (const char *key = (const char *)record + 5; *key;)
            {
                const char *value = key + strlen(key) + 1;
                if (str_eq(key, "cwd"))
                    module->folder = pe_keep(names, value);
                else if (str_eq(key, "cl"))
                    module->compiler = pe_keep(names, value);
                else if (str_eq(key, "cmd"))
                    module->arguments = pe_keep(names, value);
                else if (str_eq(key, "src"))
                    module->source = pe_keep(names, value);
                key = value + strlen(value) + 1;
            }
            break;
        }

        if (name && section)
        {
            // In an image that has a block of thread-local data, the linker counts a thread-local variable's offset
            // from the start of that block, not of the section the block is in.
            u64 address = kind == CV_LTHREAD32 && image->tls_start ? image->tls_start + offset : pe_image_address(image, section, offset);
            const char *outer = nullptr;
            for (u32 i = depth < 64 ? depth : 64; i-- > 0 && !outer && !is_function;)
                outer = scopes[i];
            text.count = 0;
            builder_printf(&text, outer ? "%s`%s" : "%s%s", outer ? outer : "", name);
            Symbol *before = symbol_find(&seen, 0, text.data);
            if (before)
                builder_printf(&text, "#%llu", (unsigned long long)++before->address);
            const char *kept = pe_keep(names, text.data);
            if (!before)
                symbol_add(&seen, 0, kept, SYMBOL_CONST, 1);
            if (address)
            {
                Image_Symbol *symbol = array_add(symbols);
                symbol->name = kept;
                symbol->address = address;
                symbol->kind = is_function ? SYMBOL_FUNCTION : kind == CV_LTHREAD32 ? SYMBOL_MUTABLE : pe_image_kind(image, section, address);
                symbol->module = owner;
                symbol->unit = unit;
            }
        }

        bool opens = function || kind == CV_THUNK32 || kind == CV_BLOCK32 || kind == CV_WITH32 || kind == CV_GMANPROC ||
                     kind == CV_LMANPROC || kind == CV_SEPCODE || kind == CV_INLINESITE || kind == CV_INLINESITE2;
        if (opens)
        {
            if (depth < 64)
                scopes[depth] = function ? pe_keep(names, function) : nullptr;
            depth++;
        }
        else if ((kind == CV_END || kind == CV_INLINESITE_END || kind == CV_PROC_ID_END) && depth)
            depth--;
    }
    builder_free(&text);
    symbol_table_free(&seen);
    free(stream);
}

// Adds every symbol the image shows the linker: functions and variables that are not file-local. The names point
// into the returned stream, which the caller keeps for as long as it uses them. `owner` is the number of the
// program's module the image is, and `exports` has the names it exports; nullptr for a patch.
static u8 *pdb_read_publics(const Pdb *pdb, const Pe_Image *image, u32 record_stream, Array<Image_Symbol> *symbols, u32 owner,
                            const Symbol_Table *exports)
{
    u32 size;
    u8 *records = pdb_stream(pdb, record_stream, &size);
    for (u32 at = 0; records && at + 4 <= size;)
    {
        u32 length = read_u16(records + at), kind = read_u16(records + at + 2);
        if (length < 2 || at + 2 + length > size)
            break;
        const u8 *record = records + at;
        at += 2 + length;
        if (kind != CV_PUB32 || length < 12)
            continue;
        u32 section = read_u16(record + 12);
        u64 address = pe_image_address(image, section, read_u32(record + 8));
        if (!address)
            continue;
        Image_Symbol *symbol = array_add(symbols);
        symbol->name = (const char *)record + 14;
        symbol->address = address;
        symbol->kind = pe_image_kind(image, section, address);
        symbol->global = true;
        symbol->exported = exports && symbol_find((Symbol_Table *)exports, 0, symbol->name);
        symbol->module = owner;
        symbol->unit = -1;
    }
    return records;
}

// --- The running program ---

static bool pe_name_is(const char *path, const char *file_name)
{
    return _stricmp(path_file_name(path), file_name) == 0;
}

// Finds the environment for the compiler that built the program, unless the program was started from a developer
// prompt and already has it. cl.exe is at <Visual Studio>/VC/Tools/MSVC/<version>/bin/Host<host>/<target>/cl.exe and
// the batch file that sets up its environment at <Visual Studio>/VC/Auxiliary/Build/vcvarsall.bat.
static void pe_find_compiler_environment(const char *compiler)
{
    if (GetEnvironmentVariableW(L"INCLUDE", nullptr, 0))
        return;
    char *path = os_real_path(compiler);
    char *target_folder = path_folder(path);
    char *host_folder = path_folder(target_folder);
    const char *target = path_file_name(target_folder), *host = path_file_name(host_folder);
    char *above = str_copy(host_folder);
    for (int i = 0; i < 5; i++)
    {
        char *parent = path_folder(above);
        free(above);
        above = parent;
    }
    char *script = str_printf("%s/Auxiliary/Build/vcvarsall.bat", above);
    if (_strnicmp(host, "Host", 4) == 0 && os_file_exists(script))
    {
        // The batch file's argument is the target, or "host_target" for a cross compiler.
        char *argument = _stricmp(host + 4, target) == 0 ? str_copy(target) : str_printf("%s_%s", host + 4, target);
        os_find_tool_environment(script, argument);
        free(argument);
    }
    else
        os_tool_environment_missing = true;
    free(script);
    free(above);
    free(host_folder);
    free(target_folder);
    free(path);
}

// Turns what the PDB says about how an object was compiled into a compile command.
static void pe_add_command(const Pdb_Module *module, const char *source, const char *object)
{
    Command *command = array_add(&pe_commands);
    command->folder = str_copy(module->folder);
    command->file = str_copy(source);
    command->output = str_copy(object);
    array_push(&command->arguments, str_copy(module->compiler));
    split_command_line(module->arguments, true, &command->arguments);
    // A file that uses a precompiled header must be compiled with the debug database the header was made with.
    if (module->database)
        array_push(&command->arguments, str_printf("-Fd%s", module->database));
    array_push(&command->arguments, str_copy(module->source)); // The PDB keeps the source file apart from the rest.
}

// Reads one loaded image of the program: its source files, how they were compiled and its symbols. Returns false,
// with the reason in `error`, if hotsplice cannot work with the image; `image` is then as it was.
static bool pe_read_module(Image *image, HMODULE handle, Builder *error)
{
    u32 index = pe_modules.count;
    Pe_Module loaded = {};
    const u8 *guid;
    const char *recorded;
    wchar_t wide[4096];
    DWORD length = GetModuleFileNameW(handle, wide, 4096);
    if (!length || length >= 4096 || !pe_image_open(&loaded.image, handle) || !pe_image_pdb(&loaded.image, &guid, &recorded))
    {
        builder_add(error, "The program has no debug information. Link it with /DEBUG:FULL.\n");
        return false;
    }
    char *plain = os_utf8(wide);
    char *module_path = os_real_path(plain);
    free(plain);

    // The PDB is where the linker wrote it, or beside the image if that has been moved since.
    char *path = os_real_path(recorded);
    if (!os_file_exists(path))
    {
        free(path);
        path = pe_with_suffix(module_path, ".pdb");
    }
    Pdb pdb;
    if (!pdb_open(&pdb, path))
    {
        builder_printf(error, "Could not read the program's debug information from %s\n", path);
        free(path);
        free(module_path);
        return false;
    }
    if (!pdb_matches(&pdb, guid))
    {
        builder_printf(error, "%s is from another build of the program\n", path);
        pdb_close(&pdb);
        free(path);
        free(module_path);
        return false;
    }

    Array<Pdb_Module> modules = {};
    u32 record_stream;
    u32 first_symbol = image->symbols.count, first_unit = image->units.count, first_command = pe_commands.count;
    pdb_read_modules(&pdb, &pe_names, &modules, &record_stream);
    pdb_read_ids(&pdb);
    static bool looked_for_environment;
    for (u32 i = 0; i < modules.count; i++)
    {
        Pdb_Module *module = &modules[i];
        u32 first = image->symbols.count;
        pdb_read_module(&pdb, &loaded.image, &pe_names, module, index, (i32)image->units.count, &image->symbols);
        // Only a file that is still on disk can be reloaded. That leaves out the C runtime's own sources, which
        // are in every program's PDB.
        char *source = nullptr;
        if (module->source && module->folder)
        {
            char *joined = path_join(module->folder, module->source);
            source = os_real_path(joined);
            free(joined);
        }
        // Nor is the file a precompiled header is made from (/Yc): compiling it again would replace the header
        // under the build and under the other files being reloaded.
        bool makes_header = module->arguments && (strstr(module->arguments, "-Yc") || strstr(module->arguments, "/Yc"));
        if (!source || !os_file_exists(source) || makes_header)
        {
            image->symbols.count = first;
            free(source);
            continue;
        }
        Image_Unit *unit = array_add(&image->units);
        unit->source = source;
        unit->object = path_join(module->folder, module->object);
        unit->module = index;
        if (module->compiler && module->arguments)
            pe_add_command(module, unit->source, unit->object);
        if (module->compiler && pe_name_is(module->compiler, "cl.exe") && !looked_for_environment)
        {
            looked_for_environment = true;
            pe_find_compiler_environment(module->compiler);
        }
    }
    array_free(&modules);
    if (image->units.count == first_unit)
    {
        builder_add(error, "The program's debug information names no source files. Compile with /Zi or /Z7 and link with "
                           "/DEBUG:FULL.\n");
        image->symbols.count = first_symbol;
        pe_commands.count = first_command;
        pdb_close(&pdb);
        free(path);
        free(module_path);
        return false;
    }
    // The stream of public symbols is never freed: the names stay in it.
    Symbol_Table exports = {};
    pe_image_exports(&loaded.image, &exports);
    pdb_read_publics(&pdb, &loaded.image, record_stream, &image->symbols, index, &exports);
    symbol_table_free(&exports);
    pdb_close(&pdb);

    Image_Module *out = array_add(&image->modules);
    out->path = module_path;
    // The PDB's identifier alone does not tell two links apart: a linker that finds the PDB of an earlier link
    // updates it and keeps the identifier. The count of updates and the time of the link do change.
    u32 link[2] = {read_u32(guid + 16), loaded.image.headers->FileHeader.TimeDateStamp};
    u64 halves[2] = {14695981039346656037ull, 0x9e3779b97f4a7c15ull};
    for (int h = 0; h < 2; h++)
    {
        for (int i = 0; i < 16; i++)
            halves[h] = (halves[h] ^ guid[i]) * 1099511628211ull;
        for (int i = 0; i < 8; i++)
            halves[h] = (halves[h] ^ ((const u8 *)link)[i]) * 1099511628211ull;
    }
    snprintf(out->build_id, sizeof(out->build_id), "%016llx%016llx", (unsigned long long)halves[0], (unsigned long long)halves[1]);
    if (index == 0)
        pe_program_pdb = path;
    else
        free(path);
    array_push(&pe_modules, loaded);
    return true;
}

// Windows' own DLLs are never patched.
static bool pe_module_is_system(HMODULE handle)
{
    wchar_t path[4096], windows[MAX_PATH];
    DWORD length = GetModuleFileNameW(handle, path, 4096);
    UINT windows_length = GetWindowsDirectoryW(windows, MAX_PATH);
    if (!length || length >= 4096)
        return true;
    return windows_length && windows_length < MAX_PATH && _wcsnicmp(path, windows, windows_length) == 0;
}

// Reads the running program: the executable, then every DLL loaded with it that has debug information naming
// source files on this machine.
static bool platform_read_program(Image *image, Builder *error)
{
    os_wait_for_restarter();
    HMODULE program = GetModuleHandleW(nullptr);
    if (!pe_read_module(image, program, error))
        return false;
    static HMODULE handles[4096];
    DWORD bytes = 0;
    if (K32EnumProcessModules(GetCurrentProcess(), handles, sizeof(handles), &bytes))
    {
        Builder reason = {}; // A DLL hotsplice cannot work with is left alone without a word.
        u32 count = bytes / sizeof(HMODULE);
        for (u32 i = 0; i < count && i < 4096; i++)
            if (handles[i] != program && !pe_module_is_system(handles[i]))
                pe_read_module(image, handles[i], &reason);
        builder_free(&reason);
    }
    return true;
}

// MSVC writes every compile command into the PDB, so a program built without compile_commands.json can still be
// reloaded. Hands those commands over and returns the PDB's path, which then stands in for compile_commands.json.
// Returns nullptr if the PDB had no commands.
static char *platform_commands_from_pdb(Array<Command> *commands)
{
    if (!pe_commands.count)
        return nullptr;
    *commands = pe_commands;
    pe_commands = {};
    log_message(HOTSPLICE_LOG_INFO, "No compile_commands.json found. Using the compile commands recorded in %s", pe_program_pdb);
    return str_copy(pe_program_pdb);
}

// --- Object files ---

struct Coff
{
    u8 *data;
    size_t size;
    bool big; // Compiled with /bigobj: room for more sections, at the price of a different header and wider symbols.
    const IMAGE_SECTION_HEADER *sections;
    u32 section_count;
    const u8 *symbols;
    u32 symbol_count; // Counts the extra records some symbols have after them.
    u32 symbol_size;
    const char *strings; // Names too long for the 8 bytes a record has for them.
    u32 strings_size;
};

struct Coff_Symbol
{
    u32 value;
    i32 section; // Counted from 1. 0: defined elsewhere. Negative: not a place in memory.
    u8 storage;
    u8 extra; // How many records after this one belong to it.
};

static bool coff_open(Coff *coff, u8 *data, size_t size)
{
    static const u8 big_id[16] = {0xc7, 0xa1, 0xba, 0xd1, 0xee, 0xba, 0xa9, 0x4b, 0xaf, 0x20, 0xfa, 0xf6, 0x6a, 0xa4, 0xdc, 0xb8};
    *coff = {};
    coff->data = data;
    coff->size = size;
    const ANON_OBJECT_HEADER_BIGOBJ *big = (const ANON_OBJECT_HEADER_BIGOBJ *)data;
    const IMAGE_FILE_HEADER *header = (const IMAGE_FILE_HEADER *)data;
    u64 sections_at, symbols_at;
    u32 machine;
    if (size >= sizeof(*big) && big->Sig1 == IMAGE_FILE_MACHINE_UNKNOWN && big->Sig2 == 0xffff && big->Version >= 2 &&
        memcmp(&big->ClassID, big_id, 16) == 0)
    {
        coff->big = true;
        machine = big->Machine;
        coff->section_count = big->NumberOfSections;
        coff->symbol_count = big->NumberOfSymbols;
        coff->symbol_size = sizeof(IMAGE_SYMBOL_EX);
        sections_at = sizeof(*big);
        symbols_at = big->PointerToSymbolTable;
    }
    else if (size >= sizeof(*header))
    {
        machine = header->Machine;
        coff->section_count = header->NumberOfSections;
        coff->symbol_count = header->NumberOfSymbols;
        coff->symbol_size = sizeof(IMAGE_SYMBOL);
        sections_at = sizeof(*header) + header->SizeOfOptionalHeader;
        symbols_at = header->PointerToSymbolTable;
    }
    else
        return false;
    u64 strings_at = symbols_at + (u64)coff->symbol_count * coff->symbol_size;
    if (machine != IMAGE_FILE_MACHINE_AMD64 || !symbols_at || strings_at + 4 > size ||
        sections_at + (u64)coff->section_count * sizeof(IMAGE_SECTION_HEADER) > size)
        return false;
    coff->sections = (const IMAGE_SECTION_HEADER *)(data + sections_at);
    coff->symbols = data + symbols_at;
    coff->strings = (const char *)data + strings_at;
    coff->strings_size = read_u32(data + strings_at);
    return strings_at + coff->strings_size <= size && coff->strings_size >= 4;
}

static bool coff_read(Coff *coff, const char *path)
{
    u8 *data;
    size_t size;
    *coff = {};
    if (!os_read_file(path, &data, &size))
        return false;
    if (!coff_open(coff, data, size))
    {
        free(data);
        *coff = {};
        return false;
    }
    return true;
}

// Reads symbol number `index` and returns its name. A short name is copied into `buffer`, which must hold 9 bytes.
static const char *coff_symbol(const Coff *coff, u32 index, Coff_Symbol *symbol, char *buffer)
{
    const u8 *record = coff->symbols + (size_t)index * coff->symbol_size;
    symbol->value = read_u32(record + 8);
    if (coff->big)
    {
        symbol->section = (i32)read_u32(record + 12);
        symbol->storage = record[18];
        symbol->extra = record[19];
    }
    else
    {
        symbol->section = (int16_t)read_u16(record + 12);
        symbol->storage = record[16];
        symbol->extra = record[17];
    }
    if (read_u32(record) == 0)
    {
        u32 offset = read_u32(record + 4);
        return offset < coff->strings_size ? coff->strings + offset : "";
    }
    memcpy(buffer, record, 8);
    buffer[8] = 0;
    return buffer;
}

static bool coff_symbol_is_common(const Coff_Symbol *symbol)
{
    // What C calls a tentative definition, "int total;" at file level: no section, and the size where the value goes.
    return symbol->storage == IMAGE_SYM_CLASS_EXTERNAL && symbol->section == 0 && symbol->value > 0;
}

static const IMAGE_RELOCATION *coff_relocations(const Coff *coff, const IMAGE_SECTION_HEADER *section, u32 *count)
{
    const IMAGE_RELOCATION *relocations = (const IMAGE_RELOCATION *)(coff->data + section->PointerToRelocations);
    *count = section->NumberOfRelocations;
    if ((u64)section->PointerToRelocations + (u64)*count * sizeof(IMAGE_RELOCATION) > coff->size)
        *count = 0;
    // A section with more relocations than fit in 16 bits says so, and puts the real number in an extra first entry.
    if ((section->Characteristics & IMAGE_SCN_LNK_NRELOC_OVFL) && *count == 0xffff)
    {
        *count = relocations->VirtualAddress;
        if (!*count || (u64)section->PointerToRelocations + (u64)*count * sizeof(IMAGE_RELOCATION) > coff->size)
            *count = 1;
        *count -= 1;
        relocations++;
    }
    return relocations;
}

// Sections that never reach the loaded patch: debug information and notes for the linker.
static bool coff_section_is_dropped(const IMAGE_SECTION_HEADER *section)
{
    return (section->Characteristics & (IMAGE_SCN_LNK_REMOVE | IMAGE_SCN_LNK_INFO | IMAGE_SCN_MEM_DISCARDABLE)) != 0;
}

static bool coff_section_is_thread_local(const IMAGE_SECTION_HEADER *section)
{
    return memcmp(section->Name, ".tls", 4) == 0;
}

// The name of the marker for one section of one object. The object's path makes it unique within a patch.
// An object compiled with a precompiled header keeps only part of its debug information; the rest is in the object
// that was compiled when the header was. Returns that object's path as the compiler recorded it, or nullptr.
static const char *coff_precompiled_object(const Coff *coff)
{
    for (u32 s = 0; s < coff->section_count; s++)
    {
        const IMAGE_SECTION_HEADER *section = &coff->sections[s];
        if (memcmp(section->Name, ".debug$T", 8) != 0 || section->SizeOfRawData < 20 ||
            (u64)section->PointerToRawData + section->SizeOfRawData > coff->size)
            continue;
        // The section starts with its format's number, 4. The first record then is the reference: its length, its
        // kind (0x1509), three numbers and the path.
        const u8 *data = coff->data + section->PointerToRawData;
        u32 length = read_u16(data + 4);
        if (read_u32(data) != 4 || read_u16(data + 6) != 0x1509 || length < 15 || 6 + length > section->SizeOfRawData)
            continue;
        const char *path = (const char *)data + 20;
        return memchr(path, 0, 6 + length - 20) ? path : nullptr;
    }
    return nullptr;
}

static void pe_marker_name(char *name, size_t size, const char *object, u32 section)
{
    snprintf(name, size, "hotsplice$%016llx$%u", (unsigned long long)str_hash(object, 0), section);
}

// Changes a freshly compiled object so it can go into a patch: every section that will be loaded gets a marker, a
// symbol at its start that the linker lists in the patch's PDB. Without the markers there would be no telling where
// the linker put a section whose only names are file-local.
static bool platform_prepare_object(const char *path, Builder *error)
{
    Coff coff;
    if (!coff_read(&coff, path))
    {
        builder_printf(error, "%s is not an x64 object file. Whole program optimization (/GL) is not supported.\n", path);
        return false;
    }
    // The new symbol table is written after everything else in the file, and the header is pointed at it. That
    // leaves the old one in place but unused, and moves nothing that something else may refer to.
    Builder table = {}, strings = {};
    builder_add_n(&table, (const char *)coff.symbols, (size_t)coff.symbol_count * coff.symbol_size);
    builder_add_n(&strings, coff.strings, coff.strings_size);
    u32 added = 0;
    for (u32 s = 0; s < coff.section_count; s++)
    {
        if (coff_section_is_dropped(&coff.sections[s]))
            continue;
        char name[64];
        pe_marker_name(name, sizeof(name), path, s + 1);
        u8 record[sizeof(IMAGE_SYMBOL_EX)] = {};
        u32 name_offset = strings.count, section = s + 1;
        memcpy(record + 4, &name_offset, 4);
        memcpy(record + 12, &section, coff.big ? 4 : 2);
        record[coff.big ? 18 : 16] = IMAGE_SYM_CLASS_EXTERNAL;
        builder_add_n(&table, (const char *)record, coff.symbol_size);
        builder_add_n(&strings, name, strlen(name) + 1);
        added++;
    }
    memcpy(strings.data, &strings.count, 4);

    Builder file = {};
    builder_add_n(&file, (const char *)coff.data, coff.size);
    u32 table_at = file.count, symbol_count = coff.symbol_count + added;
    builder_add_n(&file, table.data, table.count);
    builder_add_n(&file, strings.data, strings.count);
    memcpy(file.data + (coff.big ? 48 : 8), &table_at, 4);
    memcpy(file.data + (coff.big ? 52 : 12), &symbol_count, 4);
    bool ok = os_write_file(path, file.data, file.count);
    if (!ok)
        builder_printf(error, "Could not write %s\n", path);
    builder_free(&file);
    builder_free(&table);
    builder_free(&strings);
    free(coff.data);
    return ok;
}

// --- Linking a patch ---

// Symbols the linker itself defines for every image. The patch must get its own.
static bool pe_symbol_is_linkers(const char *name)
{
    return str_eq(name, "__ImageBase");
}

// Writes the stub: an object that defines every name in `names`. Each gets 16 bytes of code section: a jump through
// the 8 bytes that follow it, then those 8 bytes, the slot. A name starting with "__imp_" is by convention a pointer
// to the real thing, so it names the slot itself. The slots are filled in when the patch is loaded.
static bool pe_write_stub(const char *path, const Array<const char *> *names)
{
    static const u8 entry[16] = {0xff, 0x25, 0x02, 0x00, 0x00, 0x00, 0xcc, 0xcc}; // jmp [rip+2], padding, slot
    Builder code = {}, table = {}, strings = {};
    builder_add_n(&strings, "\0\0\0\0", 4);
    for (u32 i = 0; i < names->count; i++)
    {
        const char *name = names->data[i];
        bool pointer = str_starts(name, "__imp_");
        IMAGE_SYMBOL symbol = {};
        symbol.N.Name.Long = strings.count;
        symbol.Value = i * 16 + (pointer ? 8 : 0);
        symbol.SectionNumber = 1;
        symbol.Type = pointer ? 0 : 0x20; // 0x20 marks a function.
        symbol.StorageClass = IMAGE_SYM_CLASS_EXTERNAL;
        builder_add_n(&code, (const char *)entry, 16);
        builder_add_n(&table, (const char *)&symbol, sizeof(symbol));
        builder_add_n(&strings, name, strlen(name) + 1);
    }
    memcpy(strings.data, &strings.count, 4);

    IMAGE_FILE_HEADER header = {};
    header.Machine = IMAGE_FILE_MACHINE_AMD64;
    header.NumberOfSections = 1;
    header.PointerToSymbolTable = sizeof(header) + sizeof(IMAGE_SECTION_HEADER) + code.count;
    header.NumberOfSymbols = names->count;
    IMAGE_SECTION_HEADER section = {};
    memcpy(section.Name, ".text", 5);
    section.SizeOfRawData = code.count;
    section.PointerToRawData = sizeof(header) + sizeof(section);
    section.Characteristics = IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ | IMAGE_SCN_ALIGN_16BYTES;

    Builder file = {};
    builder_add_n(&file, (const char *)&header, sizeof(header));
    builder_add_n(&file, (const char *)&section, sizeof(section));
    builder_add_n(&file, builder_text(&code), code.count);
    builder_add_n(&file, builder_text(&table), table.count);
    builder_add_n(&file, strings.data, strings.count);
    bool ok = os_write_file(path, file.data, file.count);
    builder_free(&file);
    builder_free(&code);
    builder_free(&table);
    builder_free(&strings);
    return ok;
}

// Notes which names one object defines for the others and which it expects from outside.
static void pe_collect_names(const Coff *coff, Pe_Names *names, Symbol_Table *defined, Array<const char *> *wanted)
{
    Coff_Symbol symbol;
    char buffer[9];
    for (u32 i = 0; i < coff->symbol_count; i += 1 + symbol.extra)
    {
        const char *name = coff_symbol(coff, i, &symbol, buffer);
        // A weak symbol comes with a fallback, so the linker never misses it.
        if (symbol.storage == IMAGE_SYM_CLASS_WEAK_EXTERNAL || (symbol.storage == IMAGE_SYM_CLASS_EXTERNAL && symbol.section != 0) ||
            coff_symbol_is_common(&symbol))
            symbol_add(defined, 0, pe_keep(names, name), SYMBOL_CONST, 0);
        else if (symbol.storage == IMAGE_SYM_CLASS_EXTERNAL)
            array_push(wanted, pe_keep(names, name));
    }
    // An object can also ask for a symbol in its notes to the linker: #pragma comment(linker, "/include:name").
    for (u32 s = 0; s < coff->section_count; s++)
    {
        const IMAGE_SECTION_HEADER *section = &coff->sections[s];
        if (memcmp(section->Name, ".drectve", 8) != 0 || (u64)section->PointerToRawData + section->SizeOfRawData > coff->size)
            continue;
        const char *text = (const char *)coff->data + section->PointerToRawData, *end = text + section->SizeOfRawData;
        for (const char *c = text; c + 9 < end; c++)
        {
            if ((*c != '/' && *c != '-') || _strnicmp(c + 1, "include:", 8) != 0)
                continue;
            const char *start = c + 9, *stop = start;
            while (stop < end && *stop != ' ' && *stop != '"' && *stop)
                stop++;
            char *name = str_copy_n(start, (size_t)(stop - start));
            array_push(wanted, pe_keep(names, name));
            free(name);
        }
    }
}

struct Pe_Range
{
    u64 start, end;
};

// Address ranges handed to patches. A patch is loaded a moment after it is linked, and until then nothing in the
// process shows that its range is spoken for.
static Array<Pe_Range> pe_given;

// Picks where the next patch for a module is loaded: below the module and below every earlier patch for it. Code and
// data in a patch reach the module with 32-bit distances, so a patch must sit within 2 GB of it. And the tables
// Windows uses to unwind the stack hold addresses as 32-bit offsets up from the start of the patch, so what they
// refer to in the module or an earlier patch must lie above. Returns 0 if there is no room.
static u64 pe_choose_base(u32 module, u64 size)
{
    Pe_Module *target = &pe_modules[module];
    u64 top = target->lowest_patch ? target->lowest_patch : target->image.base;
    u64 reach = 0x70000000ull;
    u64 image_end = target->image.base + target->image.size;
    u64 limit = image_end > reach ? image_end - reach : 0x10000;
    size = (size + 0xffff) & ~0xffffull;
    u64 base = top > size ? (top - size) & ~0xffffull : 0;
    while (base > limit)
    {
        const Pe_Range *given = nullptr;
        for (u32 i = 0; i < pe_given.count && !given; i++)
            if (pe_given.data[i].start < base + size && pe_given.data[i].end > base)
                given = &pe_given.data[i];
        if (given)
        {
            base = given->start > size ? (given->start - size) & ~0xffffull : 0;
            continue;
        }
        MEMORY_BASIC_INFORMATION info;
        if (!VirtualQuery((void *)base, &info, sizeof(info)))
            break;
        u64 region = (u64)info.BaseAddress, region_end = region + info.RegionSize;
        if (info.State == MEM_FREE && region_end >= base + size)
        {
            target->lowest_patch = base;
            array_push(&pe_given, Pe_Range{base, base + size});
            return base;
        }
        // Something is in the way: try right below it.
        u64 obstacle = info.State == MEM_FREE ? region_end : (u64)info.AllocationBase;
        base = obstacle > size ? (obstacle - size) & ~0xffffull : 0;
    }
    return 0;
}

// The command that links patch objects into a DLL. It also writes the stub the patch is linked with.
static void platform_link_command(const Command *command, u32 module, const Patch_Unit *units, u32 unit_count, const char *library,
                                  Array<char *> *out)
{
    Pe_Names names = {};
    Symbol_Table defined = {};
    Array<const char *> wanted = {}, stubbed = {};
    Array<char *> precompiled = {};
    u64 size = 0;
    for (u32 i = 0; i < unit_count; i++)
    {
        Coff coff;
        if (!coff_read(&coff, units[i].object))
            continue;
        pe_collect_names(&coff, &names, &defined, &wanted);
        size += coff.size;
        const char *header_object = coff_precompiled_object(&coff);
        if (header_object)
        {
            char *path = path_join(command->folder, header_object);
            bool listed = false;
            for (u32 p = 0; p < precompiled.count; p++)
                listed = listed || _stricmp(precompiled[p], path) == 0;
            if (listed)
                free(path);
            else
                array_push(&precompiled, path);
        }
        free(coff.data);
    }
    // The objects of precompiled headers are linked in for their debug information, without which the linker
    // drops that of the objects made with the header. They go last, so nothing of theirs is preferred.
    for (u32 i = 0; i < precompiled.count; i++)
    {
        Coff coff;
        if (!coff_read(&coff, precompiled[i]))
            continue;
        pe_collect_names(&coff, &names, &defined, &wanted);
        size += coff.size;
        free(coff.data);
    }
    for (u32 i = 0; i < wanted.count; i++)
    {
        if (symbol_find(&defined, 0, wanted[i]) || pe_symbol_is_linkers(wanted[i]))
            continue;
        symbol_add(&defined, 0, wanted[i], SYMBOL_CONST, 0); // So it goes into the stub only once.
        array_push(&stubbed, wanted[i]);
    }
    char *stub = pe_with_suffix(library, ".stub.obj");
    pe_write_stub(stub, &stubbed);

    // The options go into a file: a patch after a header change can have more objects than fit on a command line.
    // /NOENTRY: nothing runs when the patch is loaded, so static initializers do not run a second time.
    // /FUNCTIONPADMIN: room before each function, so the next patch can redirect this one's functions.
    // /DEBUG: the patch's own PDB tells hotsplice where things went, and lets a debugger step through the new code.
    char *pdb = pe_with_suffix(library, ".pdb");
    Builder options = {};
    builder_printf(&options, "/NOLOGO /DLL /NOENTRY /NODEFAULTLIB /MACHINE:X64 /INCREMENTAL:NO /MANIFEST:NO /NOIMPLIB /NOEXP\r\n");
    builder_printf(&options, "/DEBUG:FULL /OPT:NOREF /OPT:NOICF /FUNCTIONPADMIN:16 /DYNAMICBASE:NO /IGNORE:4210\r\n");
    u64 base = pe_choose_base(module, size * 2 + 0x100000);
    if (base)
        builder_printf(&options, "/BASE:0x%llx\r\n", (unsigned long long)base);
    builder_printf(&options, "\"/OUT:%s\"\r\n\"/PDB:%s\"\r\n", library, pdb);
    for (u32 i = 0; i < unit_count; i++)
        builder_printf(&options, "\"%s\"\r\n", units[i].object);
    for (u32 i = 0; i < precompiled.count; i++)
    {
        builder_printf(&options, "\"%s\"\r\n", precompiled[i]);
        free(precompiled[i]);
    }
    array_free(&precompiled);
    if (stubbed.count)
        builder_printf(&options, "\"%s\"\r\n", stub);

    // The linker reads a file of options as UTF-16 when it starts with the byte order mark.
    char *response = pe_with_suffix(library, ".rsp");
    wchar_t *wide = os_wide(builder_text(&options));
    Builder file = {};
    builder_add_n(&file, "\xff\xfe", 2);
    builder_add_n(&file, (const char *)wide, wcslen(wide) * sizeof(wchar_t));
    os_write_file(response, file.data, file.count);
    builder_free(&file);
    free(wide);
    builder_free(&options);

    // link.exe sits beside cl.exe. Another compiler's linker has to be on the PATH.
    char *folder = path_folder(command->arguments.data[0]);
    char *linker = str_printf("%s/link.exe", folder);
    if (!folder[0] || !os_file_exists(linker))
    {
        free(linker);
        linker = str_copy("link.exe");
    }
    array_push(out, linker);
    array_push(out, str_printf("@%s", response));
    array_push(out, (char *)nullptr);
    free(folder);
    free(response);
    free(pdb);
    free(stub);
    array_free(&wanted);
    array_free(&stubbed);
    symbol_table_free(&defined);
    pe_names_free(&names);
}

// --- Loading a patch ---

// One object file of a loaded patch.
struct Pe_Object
{
    Coff coff;
    const char *path;
    i32 unit;
    u64 *landed;                // For each section, counted from 1: where it is in the patch. 0: the linker left it out.
    Array<Image_Symbol> locals; // Its file-local functions and variables as the patch's PDB lists them, by address.
};

struct Pe_Patch
{
    u32 module; // The module of the program the patch is for.
    Pe_Image image;
    Array<Pe_Object> objects;
    Array<Image_Symbol> public_list;
    Symbol_Table publics; // Every name the linker lists for the patch: markers, stub entries, the objects' own symbols.
    Symbol_Table defined; // What the patch's objects define for each other and the program, with the patch's address.
    Pe_Names names;
    u8 *public_records;
    Array<Code_Write> writes;
    Builder *error;
};

static int pe_symbol_compare(const void *a, const void *b)
{
    u64 first = ((const Image_Symbol *)a)->address, second = ((const Image_Symbol *)b)->address;
    return first < second ? -1 : first > second;
}

// The file-local symbol at exactly this address in the patch, or nullptr.
static const Image_Symbol *pe_local_at(const Pe_Object *object, u64 address)
{
    u32 low = 0, high = object->locals.count;
    while (low < high)
    {
        u32 middle = (low + high) / 2;
        if (object->locals.data[middle].address < address)
            low = middle + 1;
        else
            high = middle;
    }
    return low < object->locals.count && object->locals.data[low].address == address ? &object->locals.data[low] : nullptr;
}

// Reads the patch's objects and its PDB, and works out where each section of each object was loaded.
static bool pe_patch_read(Pe_Patch *patch, const char *library, const Patch_Unit *units, u32 unit_count)
{
    char *pdb_path = pe_with_suffix(library, ".pdb");
    Pdb pdb;
    bool opened = pdb_open(&pdb, pdb_path);
    if (!opened)
        builder_printf(patch->error, "Could not read %s\n", pdb_path);
    free(pdb_path);
    if (!opened)
        return false;

    Array<Pdb_Module> modules = {};
    u32 record_stream;
    pdb_read_modules(&pdb, &patch->names, &modules, &record_stream);
    patch->public_records = pdb_read_publics(&pdb, &patch->image, record_stream, &patch->public_list, patch->module, nullptr);
    for (u32 i = 0; i < patch->public_list.count; i++)
        symbol_add(&patch->publics, UNIT_GLOBAL, patch->public_list[i].name, SYMBOL_CONST, patch->public_list[i].address);

    // The PDB names each object the way the linker was given it.
    Array<char *> listed = {};
    for (u32 m = 0; m < modules.count; m++)
        array_push(&listed, os_real_path(modules[m].object));

    bool ok = true;
    for (u32 u = 0; u < unit_count && ok; u++)
    {
        Pe_Object *object = array_add(&patch->objects);
        object->path = units[u].object;
        object->unit = units[u].unit;
        if (!coff_read(&object->coff, object->path))
        {
            builder_printf(patch->error, "Could not read %s\n", object->path);
            ok = false;
            break;
        }
        object->landed = (u64 *)mem_alloc(sizeof(u64) * ((size_t)object->coff.section_count + 1));
        for (u32 s = 1; s <= object->coff.section_count; s++)
        {
            char name[64];
            pe_marker_name(name, sizeof(name), object->path, s);
            Symbol *marker = symbol_find(&patch->publics, UNIT_GLOBAL, name);
            object->landed[s] = marker ? marker->address : 0;
        }

        char *wanted = os_real_path(object->path);
        for (u32 m = 0; m < modules.count; m++)
            if (str_eq(listed[m], wanted))
                pdb_read_module(&pdb, &patch->image, &patch->names, &modules[m], patch->module, object->unit, &object->locals);
        free(wanted);
        qsort(object->locals.data, object->locals.count, sizeof(Image_Symbol), pe_symbol_compare);
    }

    // What the objects define for each other. When two objects bring the same inline function the linker keeps one
    // copy, and only that one has a place in the patch.
    for (u32 o = 0; o < patch->objects.count && ok; o++)
    {
        Pe_Object *object = &patch->objects[o];
        Coff_Symbol symbol;
        char buffer[9];
        for (u32 i = 0; i < object->coff.symbol_count; i += 1 + symbol.extra)
        {
            const char *name = coff_symbol(&object->coff, i, &symbol, buffer);
            if (symbol.storage != IMAGE_SYM_CLASS_EXTERNAL || str_starts(name, "hotsplice$"))
                continue;
            if (coff_symbol_is_common(&symbol))
            {
                Symbol *placed = symbol_find(&patch->publics, UNIT_GLOBAL, name);
                if (placed)
                    symbol_add(&patch->defined, UNIT_GLOBAL, pe_keep(&patch->names, name), SYMBOL_MUTABLE, placed->address);
            }
            else if (symbol.section > 0 && (u32)symbol.section <= object->coff.section_count && object->landed[symbol.section])
                symbol_add(&patch->defined, UNIT_GLOBAL, pe_keep(&patch->names, name),
                           pe_section_kind(object->coff.sections[symbol.section - 1].Characteristics),
                           object->landed[symbol.section] + symbol.value);
        }
    }
    for (u32 m = 0; m < listed.count; m++)
        free(listed[m]);
    array_free(&listed);
    array_free(&modules);
    pdb_close(&pdb);
    return ok;
}

// Looks for a function or variable in the DLLs an image was linked against.
static u64 pe_find_import(const Pe_Image *image, const char *name)
{
    const IMAGE_DATA_DIRECTORY *directory = &image->headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory->Size)
        return 0;
    const IMAGE_IMPORT_DESCRIPTOR *import = (const IMAGE_IMPORT_DESCRIPTOR *)(image->base + directory->VirtualAddress);
    for (; import->Name; import++)
    {
        HMODULE module = GetModuleHandleA((const char *)(image->base + import->Name));
        void *found = module ? (void *)GetProcAddress(module, name) : nullptr;
        if (found)
            return (u64)found;
    }
    return 0;
}

// Looks for a function or variable in the DLLs the program was linked against: first those of the module being
// patched, then those of the others.
static u64 pe_find_export(u32 module, const char *name)
{
    u64 found = pe_find_import(&pe_modules[module].image, name);
    for (u32 m = 0; m < pe_modules.count && !found; m++)
        if (m != module)
            found = pe_find_import(&pe_modules[m].image, name);
    // The routine that grows the stack for a function with large locals is part of every program's C runtime
    // library, but only linked in when some function needs it. Windows has an identical one.
    if (!found && str_eq(name, "__chkstk"))
        found = (u64)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name);
    return found;
}

// Puts an address into the stub's slot for a name. References to the name stay as the linker made them, aimed at the
// stub. Returns false if the stub has no entry for the name.
static bool pe_set_stub(Pe_Patch *patch, const char *name, u64 address)
{
    Symbol *stub = symbol_find(&patch->publics, UNIT_GLOBAL, name);
    if (!stub)
        return false;
    Code_Write write = {str_starts(name, "__imp_") ? stub->address : stub->address + 8, 8, {}};
    memcpy(write.bytes, &address, 8);
    array_push(&patch->writes, write);
    return true;
}

// Handles a symbol that the module being patched does not have and the patch does not define: finds it in another
// module or in a DLL and puts its address into the stub's slot for it.
static bool pe_fill_stub(Pe_Patch *patch, const char *name)
{
    if (!symbol_find(&patch->publics, UNIT_GLOBAL, name))
        return true;
    bool pointer = str_starts(name, "__imp_");
    u64 address = 0;
    if (pointer)
    {
        // The program may have the thing itself where the object expected to import it: in the module being
        // patched, or exported by another one whose patch added it.
        Symbol *real = program_find_global(patch->module, name + 6);
        if (real)
            address = symbol_address(real);
    }
    if (!address)
        address = pe_find_export(patch->module, pointer ? name + 6 : name);
    if (!address)
    {
        builder_printf(patch->error, "Undefined symbol %s: it is not in the program and not in a DLL the program was linked with. "
                                     "Build and restart the program to use it.\n",
                       name);
        return false;
    }
    return pe_set_stub(patch, name, address);
}

// Decides what a reference to one of an object's symbols must point at. `target` receives the address in the running
// program, or 0 when the reference is right as the linker made it. Returns false if the symbol cannot be found.
static bool pe_target(Pe_Patch *patch, const Pe_Object *object, const Coff_Symbol *symbol, const char *name, u64 *target)
{
    const Coff *coff = &object->coff;
    *target = 0;
    bool external = symbol->storage == IMAGE_SYM_CLASS_EXTERNAL;
    if (symbol->section > 0 || coff_symbol_is_common(symbol))
    {
        // Defined in this object. Functions and read-only data come from the patch; a variable that the program
        // already has keeps the program's instance, and with it its value.
        if ((u32)symbol->section > coff->section_count)
            return true;
        if (symbol->section > 0 && pe_section_kind(coff->sections[symbol->section - 1].Characteristics) != SYMBOL_MUTABLE)
            return true;
        Symbol *known = nullptr;
        if (external)
            known = program_find(patch->module, object->unit, true, name);
        else if (object->landed[symbol->section])
        {
            // A file-local variable goes by its source name, which the patch's PDB has for the address.
            const Image_Symbol *local = pe_local_at(object, object->landed[symbol->section] + symbol->value);
            if (local)
                known = program_find(patch->module, object->unit, false, local->name);
        }
        if (known && known->kind == SYMBOL_MUTABLE)
            *target = known->address;
        return true;
    }
    bool weak = symbol->storage == IMAGE_SYM_CLASS_WEAK_EXTERNAL;
    if (symbol->section != 0 || (!external && !weak) || pe_symbol_is_linkers(name))
        return true;

    // Defined outside this object.
    Symbol *known = program_find(patch->module, object->unit, true, name);
    Symbol *own = symbol_find(&patch->defined, UNIT_GLOBAL, name);
    if (own)
    {
        // Another object of the patch defines it. The same rule applies as above, and callers of a function go
        // through the program's entry so that the function has one address everywhere.
        if (known && known->kind == own->kind && own->kind != SYMBOL_CONST)
            *target = symbol_address(known);
        return true;
    }
    if (known)
    {
        // A function of another module can be more than 2 GB away, so it is called through the stub.
        bool elsewhere = !symbol_find(&program_symbols, module_scope(patch->module), name);
        if (elsewhere && known->kind == SYMBOL_FUNCTION && pe_set_stub(patch, name, symbol_address(known)))
            return true;
        *target = symbol_address(known);
        return true;
    }
    return weak || pe_fill_stub(patch, name);
}

// Re-aims one reference in the loaded patch at `target`. The object file still has what the compiler left in the
// field, a number to add to the symbol's address, so the new value is worked out from scratch.
static bool pe_aim(Pe_Patch *patch, const Pe_Object *object, const IMAGE_SECTION_HEADER *section, const IMAGE_RELOCATION *relocation,
                   u64 site, u64 target, const char *name)
{
    u32 type = relocation->Type;
    u32 width = type == IMAGE_REL_AMD64_ADDR64 ? 8 : 4;
    if (!section->PointerToRawData || (u64)relocation->VirtualAddress + width > section->SizeOfRawData)
        return true;
    const u8 *field = object->coff.data + section->PointerToRawData + relocation->VirtualAddress;
    i64 addend = (i32)read_u32(field);
    Code_Write write = {site, width, {}};
    if (type == IMAGE_REL_AMD64_ADDR64)
    {
        u64 value;
        memcpy(&value, field, 8);
        value += target;
        memcpy(write.bytes, &value, 8);
    }
    else if (type == IMAGE_REL_AMD64_ADDR32NB)
    {
        // An offset up from the start of the image. Patches are loaded below everything they refer to.
        i64 value = (i64)target + addend - (i64)patch->image.base;
        if (value < 0 || value > UINT32_MAX)
        {
            builder_printf(patch->error, "The patch was loaded where it cannot reach %s\n", name);
            return false;
        }
        u32 offset = (u32)value;
        memcpy(write.bytes, &offset, 4);
    }
    else if (type >= IMAGE_REL_AMD64_REL32 && type <= IMAGE_REL_AMD64_REL32_5)
    {
        // The processor counts from the end of the instruction, which is 4 to 9 bytes after the start of the field.
        i64 from_field = addend - 4 - (i64)(type - IMAGE_REL_AMD64_REL32);
        if (!x64_set_relative(site, from_field, target, &patch->writes))
        {
            builder_printf(patch->error, "The patch was loaded too far from %s to reach it\n", name);
            return false;
        }
        return true;
    }
    else if (type == IMAGE_REL_AMD64_SECREL)
    {
        // A thread-local variable is reached by its offset inside its module's block of them.
        const Pe_Image *owner = &pe_modules[patch->module].image;
        if (target < owner->tls_start || target >= owner->tls_end)
        {
            builder_printf(patch->error, "%s is thread-local in the new code but not in the program\n", name);
            return false;
        }
        u32 offset = (u32)((i64)(target - owner->tls_start) + addend);
        memcpy(write.bytes, &offset, 4);
    }
    else if (type == IMAGE_REL_AMD64_ABSOLUTE)
        return true;
    else
    {
        builder_printf(patch->error, "The reference to %s is of a kind hotsplice does not handle (%u)\n", name, type);
        return false;
    }
    array_push(&patch->writes, write);
    return true;
}

// Makes one object's code and data inside the loaded patch use the program's functions and variables.
static bool pe_fix_object(Pe_Patch *patch, const Pe_Object *object)
{
    const Coff *coff = &object->coff;
    for (u32 s = 0; s < coff->section_count; s++)
    {
        const IMAGE_SECTION_HEADER *section = &coff->sections[s];
        u64 landed = object->landed[s + 1];
        if (!landed)
            continue;
        u32 count;
        const IMAGE_RELOCATION *relocations = coff_relocations(coff, section, &count);
        for (u32 r = 0; r < count; r++)
        {
            const IMAGE_RELOCATION *relocation = &relocations[r];
            if (relocation->SymbolTableIndex >= coff->symbol_count)
                continue;
            Coff_Symbol symbol;
            char buffer[9];
            const char *name = coff_symbol(coff, relocation->SymbolTableIndex, &symbol, buffer);
            u64 target;
            if (!pe_target(patch, object, &symbol, name, &target))
                return false;
            if (!target)
            {
                // A thread-local variable lives in a block Windows sets up per thread from the module's own
                // list, made when the module was linked. A patch cannot add to that list.
                if (relocation->Type == IMAGE_REL_AMD64_SECREL)
                {
                    builder_printf(patch->error, "%s is a new thread-local variable. Build and restart the program to add one.\n", name);
                    return false;
                }
                continue;
            }
            if (!pe_aim(patch, object, section, relocation, landed + relocation->VirtualAddress, target, name))
                return false;
        }
    }
    return true;
}

// Notes the names an object asks the linker to export, as "/EXPORT:name" in its notes to the linker. That is what
// __declspec(dllexport) turns into.
static void coff_exports(const Coff *coff, Pe_Names *names, Symbol_Table *exports)
{
    for (u32 s = 0; s < coff->section_count; s++)
    {
        const IMAGE_SECTION_HEADER *section = &coff->sections[s];
        if (memcmp(section->Name, ".drectve", 8) != 0 || (u64)section->PointerToRawData + section->SizeOfRawData > coff->size)
            continue;
        const char *text = (const char *)coff->data + section->PointerToRawData, *end = text + section->SizeOfRawData;
        for (const char *c = text; c + 8 < end; c++)
        {
            if ((*c != '/' && *c != '-') || _strnicmp(c + 1, "export:", 7) != 0)
                continue;
            const char *start = c + 8, *stop = start;
            while (stop < end && *stop != ' ' && *stop != '"' && *stop != ',' && *stop)
                stop++;
            char *name = str_copy_n(start, (size_t)(stop - start));
            symbol_add(exports, 0, pe_keep(names, name), SYMBOL_CONST, 0);
            free(name);
        }
    }
}

// Lists what the patch's objects define, for the core to record and to redirect old functions to.
static void pe_patch_list(const Pe_Patch *patch, Image *image)
{
    Pe_Names export_names = {};
    Symbol_Table exports = {};
    for (u32 o = 0; o < patch->objects.count; o++)
        coff_exports(&patch->objects.data[o].coff, &export_names, &exports);
    for (u32 o = 0; o < patch->objects.count; o++)
    {
        const Pe_Object *object = &patch->objects.data[o];
        const Coff *coff = &object->coff;
        Symbol_Table local_names = {};
        for (u32 i = 0; i < object->locals.count; i++)
            symbol_add(&local_names, 0, object->locals.data[i].name, SYMBOL_CONST, 0);
        Coff_Symbol symbol;
        char buffer[9];
        for (u32 i = 0; i < coff->symbol_count; i += 1 + symbol.extra)
        {
            const char *name = coff_symbol(coff, i, &symbol, buffer);
            bool external = symbol.storage == IMAGE_SYM_CLASS_EXTERNAL;
            Image_Symbol found = {};
            found.unit = -1;
            if (coff_symbol_is_common(&symbol))
            {
                Symbol *placed = symbol_find((Symbol_Table *)&patch->publics, UNIT_GLOBAL, name);
                if (!placed)
                    continue;
                found.address = placed->address;
                found.kind = SYMBOL_MUTABLE;
            }
            else
            {
                if (symbol.section <= 0 || (u32)symbol.section > coff->section_count || !object->landed[symbol.section])
                    continue;
                const IMAGE_SECTION_HEADER *section = &coff->sections[symbol.section - 1];
                // A new thread-local variable has no place in any thread's block, so there is nothing to list.
                if (coff_section_is_thread_local(section) || str_starts(name, "hotsplice$") || name[0] == '.')
                    continue;
                found.address = object->landed[symbol.section] + symbol.value;
                found.kind = pe_section_kind(section->Characteristics);
            }
            if (external)
            {
                found.name = pe_keep(&pe_names, name);
                found.global = true;
                found.exported = symbol_find(&exports, 0, name) != nullptr;
            }
            else if (symbol.storage == IMAGE_SYM_CLASS_STATIC)
            {
                const Image_Symbol *local = pe_local_at(object, found.address);
                if (!local)
                    continue;
                // File-local functions that share a name, overloads for one, are only told apart by their order
                // ("name", "name#2", ...), and an edit can change the order. Sending an old one to the wrong new
                // one would be worse than leaving it: the file's own code calls the new ones directly anyway.
                if (found.kind == SYMBOL_FUNCTION)
                {
                    char *second = str_printf("%s#2", local->name);
                    bool shared = strchr(local->name, '#') || symbol_find(&local_names, 0, second) || program_find(patch->module, object->unit, false, second);
                    free(second);
                    if (shared)
                        continue;
                }
                found.name = pe_keep(&pe_names, local->name);
                found.unit = object->unit;
            }
            else
                continue;
            array_push(&image->symbols, found);
        }
        symbol_table_free(&local_names);
    }
    symbol_table_free(&exports);
    pe_names_free(&export_names);
}

// Loads a patch library for `module` and connects it to the running program. On success `image` lists what the
// patch defines, with units numbered as in `units`.
static bool platform_apply_patch(u32 module, const char *library, const Patch_Unit *units, u32 unit_count, Image *image, Builder *error)
{
    HMODULE handle = (HMODULE)os_load_library(library, error);
    if (!handle)
        return false;
    Pe_Patch patch = {};
    patch.module = module;
    patch.error = error;
    const Pe_Image *target = &pe_modules[module].image;
    bool ok = pe_image_open(&patch.image, handle);
    if (ok && (patch.image.base + patch.image.size > target->base || target->base + target->size - patch.image.base > 0x7ff00000ull))
    {
        builder_printf(error, "Windows loaded the patch at %p, which is not within reach below the module it is for at %p\n",
                       (void *)patch.image.base, (void *)target->base);
        ok = false;
    }
    ok = ok && pe_patch_read(&patch, library, units, unit_count);
    for (u32 i = 0; i < patch.objects.count && ok; i++)
        ok = pe_fix_object(&patch, &patch.objects[i]);
    if (ok && !os_write_code(patch.writes.data, patch.writes.count))
    {
        builder_add(error, "Could not write into the patch\n");
        ok = false;
    }
    if (ok)
        pe_patch_list(&patch, image);

    for (u32 i = 0; i < patch.objects.count; i++)
    {
        free(patch.objects[i].coff.data);
        free(patch.objects[i].landed);
        array_free(&patch.objects[i].locals);
    }
    array_free(&patch.objects);
    array_free(&patch.public_list);
    array_free(&patch.writes);
    symbol_table_free(&patch.publics);
    symbol_table_free(&patch.defined);
    pe_names_free(&patch.names);
    free(patch.public_records);
    // Nothing in the program points into a patch that failed, so it can go again.
    if (!ok)
        FreeLibrary(handle);
    return ok;
}
