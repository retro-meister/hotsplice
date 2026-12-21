// What hotsplice knows about the running program: its source files (units) and every function and variable in it.
// The same table also records what patches add, so a later patch finds the variables an earlier one introduced.

enum Symbol_Kind : u8
{
    SYMBOL_FUNCTION,
    SYMBOL_MUTABLE, // Writable data. Patches keep using the first instance, so values survive a reload.
    SYMBOL_CONST,   // Read-only data. Patches bring their own copy, so edited tables take effect.
};

// The unit of a symbol that is visible to the whole program, as opposed to one source file.
static const i32 UNIT_GLOBAL = -1;

struct Symbol
{
    const char *name;
    i32 unit; // Index into the units for a file-local symbol, UNIT_GLOBAL otherwise.
    Symbol_Kind kind;
    // For data: where the one true instance lives. For functions: the address callers should use, which is the
    // first version ever loaded. That version jumps to the newest one.
    u64 address;
    // Functions only: the start of every version loaded so far. All of them jump to the newest version.
    Array<u64> entries;
};

struct Symbol_Table
{
    Array<Symbol> symbols;
    u32 *slots; // Index + 1 into `symbols`, 0 when empty.
    u32 slot_count;
};

static u32 symbol_slot(Symbol_Table *table, i32 unit, const char *name, bool *found)
{
    u32 mask = table->slot_count - 1;
    u32 slot = (u32)str_hash(name, (u64)(u32)unit) & mask;
    for (;; slot = (slot + 1) & mask)
    {
        u32 index = table->slots[slot];
        if (!index)
        {
            *found = false;
            return slot;
        }
        Symbol *symbol = &table->symbols[index - 1];
        if (symbol->unit == unit && str_eq(symbol->name, name))
        {
            *found = true;
            return slot;
        }
    }
}

static Symbol *symbol_find(Symbol_Table *table, i32 unit, const char *name)
{
    if (!table->slot_count)
        return nullptr;
    bool found;
    u32 slot = symbol_slot(table, unit, name, &found);
    return found ? &table->symbols[table->slots[slot] - 1] : nullptr;
}

// Adds a symbol, or returns the existing one with that name and unit. The pointer is valid until the next add.
static Symbol *symbol_add(Symbol_Table *table, i32 unit, const char *name, Symbol_Kind kind, u64 address)
{
    if (table->symbols.count * 2 >= table->slot_count)
    {
        u32 new_count = table->slot_count ? table->slot_count * 2 : 1024;
        free(table->slots);
        table->slots = (u32 *)mem_alloc(sizeof(u32) * new_count);
        table->slot_count = new_count;
        for (u32 i = 0; i < table->symbols.count; i++)
        {
            bool found;
            u32 slot = symbol_slot(table, table->symbols[i].unit, table->symbols[i].name, &found);
            table->slots[slot] = i + 1;
        }
    }
    bool found;
    u32 slot = symbol_slot(table, unit, name, &found);
    if (found)
        return &table->symbols[table->slots[slot] - 1];
    Symbol *symbol = array_add(&table->symbols);
    symbol->name = name;
    symbol->unit = unit;
    symbol->kind = kind;
    symbol->address = address;
    if (kind == SYMBOL_FUNCTION)
        array_push(&symbol->entries, address);
    table->slots[slot] = table->symbols.count;
    return symbol;
}

static void symbol_table_free(Symbol_Table *table)
{
    for (u32 i = 0; i < table->symbols.count; i++)
        array_free(&table->symbols[i].entries);
    array_free(&table->symbols);
    free(table->slots);
    *table = {};
}

// One source file that is compiled into the program.
struct Unit
{
    char *source;         // Absolute path of the source file.
    char *object;         // The object file that was linked into the program.
    i32 command;          // Index into the compile commands, -1 if there is none.
    char *pending_object; // Compiled since the last patch and waiting to be linked into one.
    char *applied_object; // The object inside the newest applied patch.
    u32 builds;           // Counts compiles, to give every object a new name.
    bool dirty;           // Changed on disk since it was last compiled.
    bool failed;          // The last compile failed.
    bool deoptimized;     // Built without optimizations at the user's request.
    bool dependencies_known;
};

// What a platform reports about a program or a patch it has loaded.
struct Image_Symbol
{
    const char *name;
    u64 address;
    Symbol_Kind kind;
    bool global;
    i32 unit; // Index into Image::units for a file-local symbol whose file is known, -1 otherwise.
};

struct Image_Unit
{
    char *source;
    char *object;
};

struct Image
{
    Array<Image_Symbol> symbols;
    Array<Image_Unit> units;
};

static void image_free(Image *image)
{
    for (u32 i = 0; i < image->units.count; i++)
    {
        free(image->units[i].source);
        free(image->units[i].object);
    }
    array_free(&image->symbols);
    array_free(&image->units);
}

// One object file going into a patch.
struct Patch_Unit
{
    i32 unit;
    const char *object;
};

// The table every platform reads and the core writes.
static Symbol_Table program_symbols;

// Finds the instance a patch should use for one of the symbols it mentions.
static Symbol *program_find(i32 unit, bool global, const char *name)
{
    return symbol_find(&program_symbols, global ? UNIT_GLOBAL : unit, name);
}

// The address other code should use to reach a symbol.
static u64 symbol_address(const Symbol *symbol)
{
    return symbol->kind == SYMBOL_FUNCTION ? symbol->entries.data[0] : symbol->address;
}
