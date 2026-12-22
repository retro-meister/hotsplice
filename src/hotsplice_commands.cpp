// Compile commands: reading compile_commands.json, turning a command into one that writes a patch object,
// and reading the dependency files compilers write.

struct Command
{
    char *folder;            // Where the compiler runs.
    char *file;              // Source file, absolute.
    char *output;            // Object file, absolute. Empty when not recorded.
    Array<char *> arguments; // arguments[0] is the compiler.
};

// --- A JSON reader with just enough to read compile_commands.json ---

struct Json
{
    const char *at;
    bool failed;
};

static void json_skip_space(Json *json)
{
    while (*json->at == ' ' || *json->at == '\t' || *json->at == '\n' || *json->at == '\r')
        json->at++;
}

static bool json_take(Json *json, char c)
{
    json_skip_space(json);
    if (*json->at != c)
        return false;
    json->at++;
    return true;
}

// Reads a string value. Returns nullptr and sets `failed` if there is no string here.
static char *json_string(Json *json)
{
    if (!json_take(json, '"'))
    {
        json->failed = true;
        return nullptr;
    }
    Builder text = {};
    builder_add(&text, "");
    for (; *json->at && *json->at != '"'; json->at++)
    {
        if (*json->at != '\\')
        {
            builder_add_n(&text, json->at, 1);
            continue;
        }
        json->at++;
        switch (*json->at)
        {
        case 'n': builder_add(&text, "\n"); break;
        case 't': builder_add(&text, "\t"); break;
        case 'r': builder_add(&text, "\r"); break;
        case 'b': builder_add(&text, "\b"); break;
        case 'f': builder_add(&text, "\f"); break;
        case 'u': {
            u32 code = 0;
            for (int i = 0; i < 4 && json->at[1]; i++)
            {
                char c = *++json->at;
                code = code * 16 + (u32)(c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
            }
            char utf8[4];
            size_t length = 0;
            if (code < 0x80)
                utf8[length++] = (char)code;
            else if (code < 0x800)
            {
                utf8[length++] = (char)(0xc0 | (code >> 6));
                utf8[length++] = (char)(0x80 | (code & 0x3f));
            }
            else
            {
                utf8[length++] = (char)(0xe0 | (code >> 12));
                utf8[length++] = (char)(0x80 | ((code >> 6) & 0x3f));
                utf8[length++] = (char)(0x80 | (code & 0x3f));
            }
            builder_add_n(&text, utf8, length);
            break;
        }
        default: builder_add_n(&text, json->at, 1); break;
        }
    }
    if (*json->at != '"')
        json->failed = true;
    else
        json->at++;
    return text.data;
}

// Skips any value: used for keys hotsplice does not care about.
static void json_skip_value(Json *json)
{
    json_skip_space(json);
    if (*json->at == '"')
    {
        free(json_string(json));
        return;
    }
    if (*json->at == '{' || *json->at == '[')
    {
        char open = *json->at, close = open == '{' ? '}' : ']';
        json->at++;
        while (!json->failed && !json_take(json, close))
        {
            if (!*json->at)
            {
                json->failed = true;
                return;
            }
            if (open == '{')
            {
                free(json_string(json));
                if (!json_take(json, ':'))
                    json->failed = true;
            }
            json_skip_value(json);
            json_take(json, ',');
        }
        return;
    }
    while (*json->at && *json->at != ',' && *json->at != '}' && *json->at != ']')
        json->at++;
}

static bool commands_read(const char *path, Array<Command> *commands, Builder *error)
{
    u8 *data;
    size_t size;
    if (!os_read_file(path, &data, &size))
    {
        builder_printf(error, "Could not read %s\n", path);
        return false;
    }
    Json json = {(const char *)data, false};
    if (!json_take(&json, '['))
        json.failed = true;
    while (!json.failed && !json_take(&json, ']'))
    {
        if (!json_take(&json, '{'))
        {
            json.failed = true;
            break;
        }
        char *folder = nullptr, *file = nullptr, *output = nullptr, *command_line = nullptr;
        Array<char *> arguments = {};
        while (!json.failed && !json_take(&json, '}'))
        {
            char *key = json_string(&json);
            if (!key || !json_take(&json, ':'))
            {
                json.failed = true;
                break;
            }
            if (str_eq(key, "directory"))
                folder = json_string(&json);
            else if (str_eq(key, "file"))
                file = json_string(&json);
            else if (str_eq(key, "output"))
                output = json_string(&json);
            else if (str_eq(key, "command"))
                command_line = json_string(&json);
            else if (str_eq(key, "arguments") && json_take(&json, '['))
            {
                while (!json.failed && !json_take(&json, ']'))
                {
                    array_push(&arguments, json_string(&json));
                    json_take(&json, ',');
                }
            }
            else
                json_skip_value(&json);
            free(key);
            json_take(&json, ',');
        }
        json_take(&json, ',');
        if (json.failed || !file)
            continue;
        if (!arguments.count && command_line)
        {
#ifdef _WIN32
            split_command_line(command_line, true, &arguments);
#else
            split_command_line(command_line, false, &arguments);
#endif
        }
        if (!arguments.count)
            continue;
        Command *command = array_add(commands);
        command->folder = folder ? folder : str_copy("");
        char *joined = path_join(command->folder, file);
        command->file = os_real_path(joined);
        free(joined);
        command->output = output ? path_join(command->folder, output) : str_copy("");
        command->arguments = arguments;
        free(file);
        free(command_line);
    }
    free(data);
    if (json.failed)
    {
        builder_printf(error, "%s is not valid JSON\n", path);
        return false;
    }
    return true;
}

// --- Rewriting a compile command ---

static bool argument_is(const char *argument, const char *dash_form, const char *slash_form)
{
    if (dash_form && str_eq(argument, dash_form))
        return true;
#ifdef _WIN32
    if (slash_form && argument[0] == '/' && str_eq(argument + 1, slash_form + 1))
        return true;
    if (slash_form && argument[0] == '-' && str_eq(argument + 1, slash_form + 1))
        return true;
#else
    (void)slash_form;
#endif
    return false;
}

static bool compiler_is_msvc_style(const Command *command)
{
    const char *name = path_file_name(command->arguments.data[0]);
    return str_starts(name, "cl.") || str_eq(name, "cl") || str_starts(name, "clang-cl");
}

// Microsoft's own compiler, as opposed to clang-cl, which takes the same options but not all of them.
static bool compiler_is_cl(const Command *command)
{
    const char *name = path_file_name(command->arguments.data[0]);
    return str_starts(name, "cl.") || str_eq(name, "cl");
}

// Builds the argument list that compiles this command's file into `object`, with dependencies written to `depfile`.
// The returned strings belong to the command or are fresh copies; the caller frees only the array.
static void command_for_patch(const Command *command, const char *object, const char *depfile, bool deoptimize, const char *extra_flags,
                              Array<char *> *out)
{
    bool msvc = compiler_is_msvc_style(command);
    // A precompiled header (/Yu) can only be used with the debug settings it was made with, so those are kept:
    // the object then shares the build's debug database, and /FS lets it do so while a build is running.
    // Of several debug settings the compiler obeys the last and warns about the others, so only the last is passed.
    bool precompiled = false;
    u32 debug_setting = command->arguments.count;
    for (u32 i = 0; msvc && i < command->arguments.count; i++)
    {
        const char *argument = command->arguments.data[i];
        precompiled = precompiled || ((argument[0] == '/' || argument[0] == '-') && str_starts(argument + 1, "Yu"));
        if (argument_is(argument, nullptr, "/Zi") || argument_is(argument, nullptr, "/ZI") || argument_is(argument, nullptr, "/Z7"))
            debug_setting = i;
    }
    for (u32 i = 0; i < command->arguments.count; i++)
    {
        char *argument = command->arguments.data[i];
        if (msvc)
        {
            // /Fo and /Fd name the object and the debug database. The object is replaced below, and so is the
            // database: /Zi and /ZI become /Z7, which keeps the debug info inside the object. /showIncludes output
            // would only add noise.
            bool is_option = argument[0] == '/' || argument[0] == '-';
            if (is_option && (str_starts(argument + 1, "Fo") || (!precompiled && str_starts(argument + 1, "Fd"))))
            {
                if (!argument[3] && i + 1 < command->arguments.count)
                    i++;
                continue;
            }
            if (argument_is(argument, nullptr, "/showIncludes") || argument_is(argument, nullptr, "/FS"))
                continue;
            if (argument_is(argument, nullptr, "/Zi") || argument_is(argument, nullptr, "/ZI") || argument_is(argument, nullptr, "/Z7"))
            {
                if (i == debug_setting)
                    array_push(out, precompiled ? argument : str_copy("/Z7"));
                continue;
            }
            // With /GL the object holds no machine code; that is left to the linker, and a patch needs it now.
            if (argument_is(argument, nullptr, "/GL"))
                continue;
            if (deoptimize && (argument[0] == '/' || argument[0] == '-') && argument[1] == 'O' && !str_eq(argument + 1, "Od"))
                continue;
            if (deoptimize && (argument[0] == '/' || argument[0] == '-') && str_starts(argument + 1, "RTC"))
                continue;
        }
        else
        {
            if (str_eq(argument, "-o") || str_eq(argument, "-MF") || str_eq(argument, "-MT") || str_eq(argument, "-MQ"))
            {
                i++;
                continue;
            }
            if (str_eq(argument, "-MD") || str_eq(argument, "-MMD") || str_eq(argument, "-MP"))
                continue;
        }
        array_push(out, argument);
    }
    if (msvc)
    {
        array_push(out, str_printf("/Fo%s", object));
        array_push(out, str_copy("/sourceDependencies"));
        array_push(out, str_copy(depfile));
        if (precompiled)
            array_push(out, str_copy("/FS"));
        if (deoptimize)
            array_push(out, str_copy("/Od"));
    }
    else
    {
        array_push(out, str_copy("-o"));
        array_push(out, str_copy(object));
        array_push(out, str_copy("-MD"));
        array_push(out, str_copy("-MF"));
        array_push(out, str_copy(depfile));
        if (deoptimize)
            array_push(out, str_copy("-O0"));
#if defined(__linux__)
        // A patch is linked as position-independent code. A file of a shared library is already compiled that way
        // (-fPIC), and has to stay so: it reaches the library's exported variables through pointers, which is what
        // lets a patch find them when they live in the program. Giving every function and variable a section of
        // its own lets hotsplice tell which variable each reference in the object is to.
        bool library_code = false;
        for (u32 i = 1; i < command->arguments.count; i++)
        {
            const char *argument = command->arguments.data[i];
            if (str_eq(argument, "-fPIC") || str_eq(argument, "-fpic"))
                library_code = true;
            else if (str_starts(argument, "-fPIE") || str_starts(argument, "-fpie") || str_starts(argument, "-fno-pi") || str_starts(argument, "-fno-PI"))
                library_code = false;
        }
        if (!library_code)
            array_push(out, str_copy("-fPIE"));
        array_push(out, str_copy("-ffunction-sections"));
        array_push(out, str_copy("-fdata-sections"));
#endif
    }
    if (extra_flags && extra_flags[0])
        split_command_line(extra_flags, false, out);
    array_push(out, (char *)nullptr);
}

// cl.exe prints the name of the file it compiles before anything else. Removes that line, so that a compile
// without warnings has no output.
static void command_clean_output(const Command *command, Builder *output)
{
    const char *name = path_file_name(command->file);
    size_t length = strlen(name);
    if (!compiler_is_msvc_style(command) || output->count < length)
        return;
    for (size_t i = 0; i < length; i++)
    {
        char a = output->data[i], b = name[i];
        if ((a >= 'A' && a <= 'Z' ? a + 32 : a) != (b >= 'A' && b <= 'Z' ? b + 32 : b))
            return;
    }
    if (output->data[length] == '\r')
        length++;
    if (output->data[length] != '\n')
        return;
    length++;
    memmove(output->data, output->data + length, output->count - length + 1);
    output->count -= (u32)length;
}

// Builds the argument list that only lists the headers this command's file includes, into `depfile`.
static void command_for_dependencies(const Command *command, const char *depfile, Array<char *> *out)
{
    if (compiler_is_cl(command))
    {
        // /Zs stops after checking the code, so no object is written.
        for (u32 i = 0; i < command->arguments.count; i++)
        {
            char *argument = command->arguments.data[i];
            bool is_option = argument[0] == '/' || argument[0] == '-';
            if (is_option && (str_starts(argument + 1, "Fo") || str_starts(argument + 1, "Fd")))
            {
                if (!argument[3] && i + 1 < command->arguments.count)
                    i++;
                continue;
            }
            if (argument_is(argument, nullptr, "/showIncludes") || argument_is(argument, nullptr, "/FS"))
                continue;
            array_push(out, argument);
        }
        array_push(out, str_copy("/Zs"));
        array_push(out, str_copy("/sourceDependencies"));
        array_push(out, str_copy(depfile));
        array_push(out, (char *)nullptr);
        return;
    }
    for (u32 i = 0; i < command->arguments.count; i++)
    {
        char *argument = command->arguments.data[i];
        if (str_eq(argument, "-o") || str_eq(argument, "-MF") || str_eq(argument, "-MT") || str_eq(argument, "-MQ"))
        {
            i++;
            continue;
        }
        if (str_eq(argument, "-MD") || str_eq(argument, "-MMD") || str_eq(argument, "-MP") || str_eq(argument, "-c"))
            continue;
        array_push(out, argument);
    }
    array_push(out, str_copy("-M"));
    array_push(out, str_copy("-MF"));
    array_push(out, str_copy(depfile));
    array_push(out, (char *)nullptr);
}

// --- Dependency files ---

// Reads a Makefile-style dependency file ("object: header header ...") and adds each dependency.
static void depfile_read_make(const char *text, const char *folder, Array<char *> *dependencies)
{
    const char *c = text;
    // Skip the target, up to the first colon that is followed by white space.
    while (*c && !(*c == ':' && (c[1] == ' ' || c[1] == '\t' || c[1] == '\n' || c[1] == '\r' || c[1] == '\\')))
        c++;
    if (*c)
        c++;
    Builder path = {};
    for (;; c++)
    {
        bool end = !*c || *c == ' ' || *c == '\t' || *c == '\n' || *c == '\r';
        if (*c == '\\' && (c[1] == '\n' || c[1] == '\r'))
            end = true;
        if (end)
        {
            if (path.count)
            {
                char *joined = path_join(folder, path.data);
                array_push(dependencies, joined);
                path.count = 0;
            }
            if (!*c)
                break;
            continue;
        }
        if (*c == '\\' && c[1] == ' ')
            c++;
        else if (*c == '$' && c[1] == '$')
            c++;
        builder_add_n(&path, c, 1);
    }
    builder_free(&path);
}

// Reads the JSON that MSVC's /sourceDependencies writes and adds every entry of "Includes".
static void depfile_read_msvc(const char *text, Array<char *> *dependencies)
{
    const char *includes = strstr(text, "\"Includes\"");
    if (!includes)
        return;
    Json json = {includes + 10, false};
    if (!json_take(&json, ':') || !json_take(&json, '['))
        return;
    while (!json.failed && !json_take(&json, ']'))
    {
        char *path = json_string(&json);
        if (path)
        {
            // MSVC writes these paths in lower case. The real path has the case every other path here has.
            array_push(dependencies, os_real_path(path));
            free(path);
        }
        json_take(&json, ',');
    }
}

static void depfile_read(const char *path, const char *folder, Array<char *> *dependencies)
{
    u8 *data;
    size_t size;
    if (!os_read_file(path, &data, &size))
        return;
    const char *text = (const char *)data;
    while (*text == ' ' || *text == '\n' || *text == '\r' || *text == '\t')
        text++;
    if (*text == '{')
        depfile_read_msvc(text, dependencies);
    else
        depfile_read_make(text, folder, dependencies);
    free(data);
}

// Reads the output of `ninja -t deps`: an "object: #deps" line followed by indented dependency paths.
// Calls `found` for each dependency with the object it belongs to.
static void ninja_deps_read(const char *text, const char *folder, void (*found)(const char *object, const char *dependency))
{
    char *object = nullptr;
    const char *line = text;
    while (*line)
    {
        const char *end = line;
        while (*end && *end != '\n')
            end++;
        size_t length = (size_t)(end - line);
        while (length && (line[length - 1] == '\r' || line[length - 1] == ' '))
            length--;
        if (length && line[0] != ' ' && line[0] != '\t')
        {
            const char *marker = nullptr;
            for (size_t i = 0; i + 7 <= length; i++)
                if (memcmp(line + i, ": #deps", 7) == 0)
                    marker = line + i;
            free(object);
            object = nullptr;
            if (marker)
            {
                char *relative = str_copy_n(line, (size_t)(marker - line));
                object = path_join(folder, relative);
                free(relative);
            }
        }
        else if (length && object)
        {
            const char *start = line;
            while (*start == ' ' || *start == '\t')
                start++;
            char *relative = str_copy_n(start, length - (size_t)(start - line));
            char *dependency = path_join(folder, relative);
            found(object, dependency);
            free(relative);
            free(dependency);
        }
        line = *end ? end + 1 : end;
    }
    free(object);
}
