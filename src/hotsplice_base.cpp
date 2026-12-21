// Small helpers used everywhere: memory, arrays, strings and paths.
// hotsplice uses no C++ standard library, so it links into plain C programs.

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t i32;
typedef int64_t i64;

static void *mem_alloc(size_t size)
{
    void *memory = calloc(1, size ? size : 1);
    if (!memory)
        abort();
    return memory;
}

static void *mem_resize(void *memory, size_t size)
{
    memory = realloc(memory, size ? size : 1);
    if (!memory)
        abort();
    return memory;
}

// A growable array of plain data. New slots are zeroed.
template <typename T> struct Array
{
    T *data;
    u32 count;
    u32 capacity;

    T &operator[](u32 index) { return data[index]; }
};

template <typename T> static T *array_add(Array<T> *array)
{
    if (array->count == array->capacity)
    {
        array->capacity = array->capacity ? array->capacity * 2 : 16;
        array->data = (T *)mem_resize(array->data, sizeof(T) * array->capacity);
    }
    T *slot = &array->data[array->count++];
    memset((void *)slot, 0, sizeof(T));
    return slot;
}

template <typename T> static void array_push(Array<T> *array, T value)
{
    *array_add(array) = value;
}

template <typename T> static void array_free(Array<T> *array)
{
    free(array->data);
    *array = {};
}

static bool str_eq(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}

static bool str_starts(const char *text, const char *prefix)
{
    return strncmp(text, prefix, strlen(prefix)) == 0;
}

static bool str_ends(const char *text, const char *suffix)
{
    size_t text_length = strlen(text), suffix_length = strlen(suffix);
    return text_length >= suffix_length && memcmp(text + text_length - suffix_length, suffix, suffix_length) == 0;
}

static char *str_copy_n(const char *text, size_t length)
{
    char *copy = (char *)mem_alloc(length + 1);
    memcpy(copy, text, length);
    return copy;
}

static char *str_copy(const char *text)
{
    return str_copy_n(text, strlen(text));
}

static char *str_printf(const char *format, ...)
{
    va_list args, args_copy;
    va_start(args, format);
    va_copy(args_copy, args);
    int length = vsnprintf(nullptr, 0, format, args);
    va_end(args);
    char *text = (char *)mem_alloc((size_t)length + 1);
    vsnprintf(text, (size_t)length + 1, format, args_copy);
    va_end(args_copy);
    return text;
}

static u64 str_hash(const char *text, u64 seed)
{
    u64 hash = 1469598103934665603ull ^ (seed * 0x9e3779b97f4a7c15ull);
    for (; *text; text++)
        hash = (hash ^ (u8)*text) * 1099511628211ull;
    return hash;
}

// A growable string. `data` is always zero-terminated once anything has been added.
struct Builder
{
    char *data;
    u32 count;
    u32 capacity;
};

static void builder_add_n(Builder *builder, const char *text, size_t length)
{
    if (builder->count + length + 1 > builder->capacity)
    {
        builder->capacity = (u32)((builder->count + length + 1) * 2);
        builder->data = (char *)mem_resize(builder->data, builder->capacity);
    }
    memcpy(builder->data + builder->count, text, length);
    builder->count += (u32)length;
    builder->data[builder->count] = 0;
}

static void builder_add(Builder *builder, const char *text)
{
    builder_add_n(builder, text, strlen(text));
}

static void builder_printf(Builder *builder, const char *format, ...)
{
    va_list args, args_copy;
    va_start(args, format);
    va_copy(args_copy, args);
    int length = vsnprintf(nullptr, 0, format, args);
    va_end(args);
    if (builder->count + (u32)length + 1 > builder->capacity)
    {
        builder->capacity = (builder->count + (u32)length + 1) * 2;
        builder->data = (char *)mem_resize(builder->data, builder->capacity);
    }
    vsnprintf(builder->data + builder->count, (size_t)length + 1, format, args_copy);
    va_end(args_copy);
    builder->count += (u32)length;
}

static const char *builder_text(Builder *builder)
{
    return builder->data ? builder->data : "";
}

static void builder_free(Builder *builder)
{
    free(builder->data);
    *builder = {};
}

static bool path_is_separator(char c)
{
#ifdef _WIN32
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

static bool path_is_absolute(const char *path)
{
#ifdef _WIN32
    return (path[0] && path[1] == ':') || path_is_separator(path[0]);
#else
    return path[0] == '/';
#endif
}

static const char *path_file_name(const char *path)
{
    const char *name = path;
    for (const char *c = path; *c; c++)
        if (path_is_separator(*c))
            name = c + 1;
    return name;
}

// The folder part of a path, without the trailing separator.
static char *path_folder(const char *path)
{
    const char *name = path_file_name(path);
    size_t length = (size_t)(name - path);
    while (length > 1 && path_is_separator(path[length - 1]))
        length--;
    return str_copy_n(path, length);
}

// Joins `path` onto `folder` unless it is already absolute, then removes "." and ".." parts.
// The result uses forward slashes. It does not touch the disk; see os_real_path() for that.
static char *path_join(const char *folder, const char *path)
{
    Builder joined = {};
    if (!path_is_absolute(path) && folder && folder[0])
    {
        builder_add(&joined, folder);
        builder_add(&joined, "/");
    }
    builder_add(&joined, path);

    char *text = joined.data;
    size_t length = joined.count;
    char *out = (char *)mem_alloc(length + 2);
    size_t out_length = 0;
    size_t i = 0;
    size_t root = 0;
#ifdef _WIN32
    if (length >= 2 && text[1] == ':')
    {
        out[out_length++] = text[0];
        out[out_length++] = ':';
        i = 2;
    }
#endif
    if (i < length && path_is_separator(text[i]))
    {
        out[out_length++] = '/';
        i++;
    }
    root = out_length;
    while (i < length)
    {
        size_t start = i;
        while (i < length && !path_is_separator(text[i]))
            i++;
        size_t part = i - start;
        while (i < length && path_is_separator(text[i]))
            i++;
        if (part == 0 || (part == 1 && text[start] == '.'))
            continue;
        if (part == 2 && text[start] == '.' && text[start + 1] == '.' && out_length > root)
        {
            while (out_length > root && out[out_length - 1] != '/')
                out_length--;
            if (out_length > root)
                out_length--;
            continue;
        }
        if (out_length > root)
            out[out_length++] = '/';
        memcpy(out + out_length, text + start, part);
        out_length += part;
    }
    out[out_length] = 0;
    builder_free(&joined);
    return out;
}

// Turns any text into something safe to use as a file name.
static char *path_safe_name(const char *text)
{
    char *name = str_copy(text);
    for (char *c = name; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '.' || *c == '-'))
            *c = '_';
    return name;
}

// Splits a command line into arguments the way a POSIX shell would: quotes group words, a backslash keeps the next
// character. With `windows_rules` it follows the Microsoft C runtime instead, where a backslash is only special
// before a double quote.
static void split_command_line(const char *command, bool windows_rules, Array<char *> *arguments)
{
    const char *c = command;
    for (;;)
    {
        while (*c == ' ' || *c == '\t' || *c == '\n' || *c == '\r')
            c++;
        if (!*c)
            return;
        Builder argument = {};
        builder_add(&argument, "");
        char quote = 0;
        for (; *c; c++)
        {
            if (!quote && (*c == ' ' || *c == '\t' || *c == '\n' || *c == '\r'))
                break;
            if (windows_rules)
            {
                if (*c == '\\')
                {
                    size_t slashes = 0;
                    while (c[slashes] == '\\')
                        slashes++;
                    if (c[slashes] == '"')
                    {
                        for (size_t i = 0; i < slashes / 2; i++)
                            builder_add(&argument, "\\");
                        c += slashes - 1;
                        if (slashes % 2)
                        {
                            builder_add(&argument, "\"");
                            c++;
                        }
                    }
                    else
                    {
                        builder_add_n(&argument, c, slashes);
                        c += slashes - 1;
                    }
                }
                else if (*c == '"')
                    quote = quote ? 0 : '"';
                else
                    builder_add_n(&argument, c, 1);
                continue;
            }
            if (quote == '\'')
            {
                if (*c == '\'')
                    quote = 0;
                else
                    builder_add_n(&argument, c, 1);
            }
            else if (*c == '\\' && c[1] && (!quote || c[1] == '"' || c[1] == '\\' || c[1] == '$' || c[1] == '`'))
            {
                c++;
                builder_add_n(&argument, c, 1);
            }
            else if (*c == '"')
                quote = quote ? 0 : '"';
            else if (*c == '\'' && !quote)
                quote = '\'';
            else
                builder_add_n(&argument, c, 1);
        }
        array_push(arguments, argument.data);
    }
}
