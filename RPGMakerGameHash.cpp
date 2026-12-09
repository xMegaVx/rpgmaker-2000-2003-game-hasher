#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <new>
#include <vector>

struct GameFile {
    wchar_t filename[MAX_PATH];
    char name[MAX_PATH * 3];
};

static bool find_game_files(std::vector<GameFile>& files)
{
    WIN32_FIND_DATAW entry;
    HANDLE search = FindFirstFileW(L"*", &entry);
    if (search == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "Could not open the current directory (Windows error %lu).\n", GetLastError());
        return false;
    }

    bool has_database = false;
    bool has_map_tree = false;
    bool has_map = false;
    DWORD error = ERROR_SUCCESS;

    do {
        if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            continue;
        }

        // Fold ASCII only so the hash is independent of the Windows locale

        wchar_t lowercase[MAX_PATH];
        std::size_t length = std::wcslen(entry.cFileName);
        for (std::size_t i = 0; i <= length; ++i) {
            wchar_t c = entry.cFileName[i];
            lowercase[i] = static_cast<wchar_t>((c >= L'A' && c <= L'Z') ? c + (L'a' - L'A') : c);
        }

        bool database = std::wcscmp(lowercase, L"rpg_rt.ldb") == 0;
        bool map_tree = std::wcscmp(lowercase, L"rpg_rt.lmt") == 0;
        bool map = length >= 7 && std::wcsncmp(lowercase, L"map", 3) == 0 &&
                   std::wcscmp(lowercase + length - 4, L".lmu") == 0;

        // Installations can use different launchers and assets for the same game

        if (!database && !map_tree && !map) {
            continue;
        }

        GameFile file{};
        std::wcscpy(file.filename, entry.cFileName);
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, lowercase, -1,
                                 file.name, sizeof(file.name), nullptr, nullptr)) {
            error = GetLastError();
            break;
        }

        try {
            files.push_back(file);
        } catch (const std::bad_alloc&) {
            error = ERROR_NOT_ENOUGH_MEMORY;
            break;
        }
        has_database |= database;
        has_map_tree |= map_tree;
        has_map |= map;
    } while (FindNextFileW(search, &entry));

    if (error == ERROR_SUCCESS) {
        error = GetLastError();
    }
    FindClose(search);

    if (error != ERROR_NO_MORE_FILES) {
        std::fprintf(stderr, "Could not list game files (Windows error %lu).\n", error);
        return false;
    }
    if (!has_database) {
        std::fputs("RPG_RT.ldb is missing from the current directory.\n", stderr);
    }
    if (!has_map_tree) {
        std::fputs("RPG_RT.lmt is missing from the current directory.\n", stderr);
    }
    if (!has_map) {
        std::fputs("No Map*.lmu files found in the current directory.\n", stderr);
    }
    return has_database && has_map_tree && has_map;
}

struct LmtReader {
    const unsigned char *data = nullptr;
    std::size_t left = 0;

    bool number(std::uint32_t& value)
    {
        value = 0;
        for (int i = 0; i < 5 && left; ++i) {
            const unsigned int byte = *data++;
            --left;
            if (value > (UINT32_MAX >> 7)) {
                return false;
            }
            value = (value << 7) | (byte & 0x7f);
            if ((byte & 0x80) == 0) {
                return true;
            }
        }
        return false;
    }

    bool take(std::uint32_t size, LmtReader& payload)
    {
        if (size > left) {
            return false;
        }
        payload = {data, size};
        data += size;
        left -= size;
        return true;
    }

    bool chunk(std::uint32_t& tag, LmtReader& payload)
    {
        std::uint32_t size;
        return number(tag) && (tag == 0 || (number(size) && take(size, payload)));
    }

    bool scalar(std::uint32_t& value)
    {
        return number(value) && left == 0;
    }
};

static void put_u32(std::vector<unsigned char>& out, std::uint32_t value)
{
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<unsigned char>(value >> shift));
    }
}

static bool read_encounters(LmtReader list, std::vector<std::uint32_t>& troops)
{
    std::uint32_t count;
    if (!list.number(count) || count > list.left / 2) {
        return false;
    }

    troops.clear();
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t row_id;
        if (!list.number(row_id)) {
            return false;
        }

        std::uint32_t troop = 0;
        std::uint32_t tag;
        LmtReader field;
        do {
            if (!list.chunk(tag, field) || (tag == 1 && !field.scalar(troop))) {
                return false;
            }
        } while (tag != 0);

        // The game picks from this list by index, so order and repeated troops matter

        troops.push_back(troop);
    }
    return list.left == 0;
}

static bool append_map_info(LmtReader& lmt, std::vector<unsigned char>& out)
{
    std::uint32_t id;
    if (!lmt.number(id)) {
        return false;
    }

    std::uint32_t parent = 0, type = UINT32_MAX;
    std::uint32_t teleport = 0, escape = 0, save = 0;
    std::uint32_t steps = 25;
    std::array<unsigned char, 16> bounds{};
    std::vector<std::uint32_t> troops;

    // Read only the chunks the game uses for layout, permissions or encounters

    for (;;) {
        std::uint32_t tag;
        LmtReader field;
        if (!lmt.chunk(tag, field)) {
            return false;
        }
        if (tag == 0) {
            break;
        }

        std::uint32_t *value = nullptr;
        switch (tag) {
        case 0x02: value = &parent; break;
        case 0x04: value = &type; break;
        case 0x1f: value = &teleport; break;
        case 0x20: value = &escape; break;
        case 0x21: value = &save; break;
        case 0x29:
            if (!read_encounters(field, troops)) {
                return false;
            }
            break;
        case 0x2c: value = &steps; break;
        case 0x33:
            if (field.left != bounds.size()) {
                return false;
            }
            std::copy_n(field.data, bounds.size(), bounds.begin());
            break;
        }
        if (value && !field.scalar(*value)) {
            return false;
        }
    }

    constexpr std::uint32_t area = 2;
    put_u32(out, id);
    put_u32(out, type);
    put_u32(out, parent);
    put_u32(out, teleport);
    put_u32(out, escape);
    put_u32(out, save);
    put_u32(out, type == area ? 0 : steps);
    if (type != area) {
        bounds.fill(0);
    }
    out.insert(out.end(), bounds.begin(), bounds.end());
    put_u32(out, static_cast<std::uint32_t>(troops.size()));
    for (std::uint32_t troop : troops) {
        put_u32(out, troop);
    }
    return true;
}

static bool append_start_positions(LmtReader lmt, std::vector<unsigned char>& out)
{
    // Store map ID, X and Y for the player, boat, ship and airship in that order

    constexpr std::uint32_t tags[] = {1, 2, 3, 11, 12, 13, 21, 22, 23, 31, 32, 33};
    std::uint32_t positions[sizeof(tags) / sizeof(tags[0])]{};
    while (lmt.left != 0) {
        std::uint32_t tag;
        LmtReader field;
        if (!lmt.chunk(tag, field)) {
            return false;
        }
        if (tag == 0) {
            break;
        }
        for (std::size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); ++i) {
            if (tags[i] == tag && !field.scalar(positions[i])) {
                return false;
            }
        }
    }
    for (std::uint32_t position : positions) {
        put_u32(out, position);
    }
    return true;
}

static bool normalize_lmt(LmtReader lmt, std::vector<unsigned char>& out)
{
    constexpr char header[] = "LcfMapTree";
    std::uint32_t length, count;
    LmtReader signature;
    if (!lmt.number(length) || length != sizeof(header) - 1 || !lmt.take(length, signature) ||
        std::memcmp(signature.data, header, length) != 0 ||
        !lmt.number(count) || count > lmt.left / 2) {
        return false;
    }

    // LMT1 identifies this byte layout, which is independent of the source chunk order

    out.assign({'L', 'M', 'T', '1'});
    put_u32(out, count);
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!append_map_info(lmt, out)) {
            return false;
        }
    }

    // Tree display order and the selected map belong to the editor

    if (!lmt.number(count) || count >= lmt.left) {
        return false;
    }
    std::uint32_t editor_value;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!lmt.number(editor_value)) {
            return false;
        }
    }
    return lmt.number(editor_value) && append_start_positions(lmt, out);
}

static bool read_block(HANDLE input, unsigned char *bytes, DWORD request, DWORD& count, const char *name)
{
    if (!ReadFile(input, bytes, request, &count, nullptr)) {
        std::fprintf(stderr, "Could not read %s (Windows error %lu).\n", name, GetLastError());
        return false;
    }
    if (count == 0) {
        std::fprintf(stderr, "%s ended before reaching the size reported when it was opened.\n", name);
        return false;
    }
    return true;
}

static bool read_lmt(HANDLE input, std::uint64_t size, const char *name, std::vector<unsigned char>& out)
{
    if (size == 0 || size > MAXDWORD) {
        std::fprintf(stderr, "Unsupported map tree size for %s.\n", name);
        return false;
    }

    try {
        std::vector<unsigned char> bytes(static_cast<std::size_t>(size));
        for (std::size_t offset = 0; offset < bytes.size();) {
            const auto request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 64 * 1024));
            DWORD count;
            if (!read_block(input, bytes.data() + offset, request, count, name)) {
                return false;
            }
            offset += count;
        }
        if (!normalize_lmt({bytes.data(), bytes.size()}, out)) {
            std::fprintf(stderr, "Could not parse %s as an RPG Maker 2000/2003 map tree.\n", name);
            return false;
        }
        if (out.size() > MAXDWORD) {
            std::fprintf(stderr, "The normalized map tree for %s is too large to hash.\n", name);
            return false;
        }
    } catch (const std::bad_alloc&) {
        std::fprintf(stderr, "Ran out of memory while reading %s.\n", name);
        return false;
    }
    return true;
}

static bool hash_contents(BCRYPT_HASH_HANDLE hash, unsigned char *bytes, DWORD count, const char *name)
{
    const NTSTATUS status = BCryptHashData(hash, bytes, count, 0);
    if (status < 0) {
        std::fprintf(stderr, "Could not hash the contents of %s (BCrypt status 0x%08lX).\n",
                     name, static_cast<unsigned long>(status));
        return false;
    }
    return true;
}

static bool hash_file(BCRYPT_HASH_HANDLE hash, const GameFile *file)
{
    HANDLE input = CreateFileW(file->filename, GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (input == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error == ERROR_SHARING_VIOLATION) {
            std::fprintf(stderr, "Could not open %s because another program has it locked.\n", file->name);
        } else {
            std::fprintf(stderr, "Could not open %s (Windows error %lu).\n", file->name, error);
        }
        return false;
    }

    LARGE_INTEGER size;
    bool ok = false;
    if (!GetFileSizeEx(input, &size)) {
        std::fprintf(stderr, "Could not get the size of %s (Windows error %lu).\n",
                file->name, GetLastError());
        CloseHandle(input);
        return false;
    }

    const bool is_lmt = std::strcmp(file->name, "rpg_rt.lmt") == 0;
    std::vector<unsigned char> lmt;
    const auto disk_size = static_cast<std::uint64_t>(size.QuadPart);
    if (is_lmt && !read_lmt(input, disk_size, file->name, lmt)) {
        CloseHandle(input);
        return false;
    }

    // Use the size of the bytes fed to MD5, which can differ from the LMT file size

    unsigned char size_bytes[8];
    std::uint64_t remaining = is_lmt ? lmt.size() : disk_size;
    for (unsigned int i = 0; i < sizeof(size_bytes); ++i) {
        size_bytes[i] = static_cast<unsigned char>(remaining >> (8 * i));
    }
    NTSTATUS status = BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char *>(file->name)),
                                    static_cast<ULONG>(std::strlen(file->name) + 1), 0);
    if (status >= 0) {
        status = BCryptHashData(hash, size_bytes, sizeof(size_bytes), 0);
    }
    if (status < 0) {
        std::fprintf(stderr, "Could not hash the header of %s (BCrypt status 0x%08lX).\n",
                     file->name, static_cast<unsigned long>(status));
        goto done;
    }

    if (is_lmt) {
        ok = hash_contents(hash, lmt.data(), static_cast<DWORD>(lmt.size()), file->name);
        goto done;
    }

    unsigned char buffer[64 * 1024];
    while (remaining > 0) {
        const auto request = static_cast<DWORD>(std::min<std::uint64_t>(remaining, sizeof(buffer)));
        DWORD count;
        if (!read_block(input, buffer, request, count, file->name) ||
            !hash_contents(hash, buffer, count, file->name)) {
            goto done;
        }
        remaining -= count;
    }
    ok = true;

done:
    CloseHandle(input);
    return ok;
}

// Windows can list the same files in a different order on another machine

static bool game_md5(std::vector<GameFile>& files, unsigned char digest[16])
{
    std::sort(files.begin(), files.end(), [](const GameFile& left, const GameFile& right) {
        return std::strcmp(left.name, right.name) < 0;
    });
    for (std::size_t i = 1; i < files.size(); ++i) {
        if (std::strcmp(files[i - 1].name, files[i].name) == 0) {
            std::fprintf(stderr, "Two files have the same normalized name: %s.\n", files[i].name);
            return false;
        }
    }

    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    NTSTATUS status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_MD5_ALGORITHM, nullptr, 0);
    if (status < 0) {
        std::fprintf(stderr, "Could not open the Windows MD5 provider (BCrypt status 0x%08lX).\n",
                     static_cast<unsigned long>(status));
        goto done;
    }
    status = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
    if (status < 0) {
        std::fprintf(stderr, "Could not start a new MD5 calculation (BCrypt status 0x%08lX).\n",
                     static_cast<unsigned long>(status));
        goto done;
    }

    for (const GameFile& file : files) {
        if (!hash_file(hash, &file)) {
            goto done;
        }
    }
    status = BCryptFinishHash(hash, digest, 16, 0);
    if (status < 0) {
        std::fprintf(stderr, "Could not finalize the MD5 hash (BCrypt status 0x%08lX).\n",
                     static_cast<unsigned long>(status));
        goto done;
    }
    ok = true;

done:
    if (hash) {
        BCryptDestroyHash(hash);
    }
    if (algorithm) {
        BCryptCloseAlgorithmProvider(algorithm, 0);
    }
    return ok;
}

static std::unique_ptr<wchar_t[]> read_game_ini()
{
    FILE *input = std::fopen("RPG_RT.ini", "rb");
    if (!input) {
        return nullptr;
    }

    long length;
    if (std::fseek(input, 0, SEEK_END) != 0 || (length = std::ftell(input)) <= 0 ||
        std::fseek(input, 0, SEEK_SET) != 0) {
        std::fclose(input);
        return nullptr;
    }

    std::size_t size = static_cast<std::size_t>(length);
    std::unique_ptr<unsigned char[]> bytes(new (std::nothrow) unsigned char[size]);
    if (!bytes) {
        std::fclose(input);
        return nullptr;
    }
    std::size_t read = std::fread(bytes.get(), 1, size, input);
    std::fclose(input);
    if (read != size) {
        return nullptr;
    }

    std::unique_ptr<wchar_t[]> text;

    // RPG_RT.ini may come from a Windows setup that stored titles in a local code page

    bool utf16le = size >= 2 && bytes[0] == 0xff && bytes[1] == 0xfe;
    bool utf16be = size >= 2 && bytes[0] == 0xfe && bytes[1] == 0xff;
    if (utf16le || utf16be) {
        if (size % 2 == 0) {
            std::size_t units = size / 2 - 1;
            text.reset(new (std::nothrow) wchar_t[units + 1]);
            if (text) {
                for (std::size_t i = 0; i < units; ++i) {
                    std::size_t offset = 2 + i * 2;
                    unsigned int lo = bytes[offset + (utf16be ? 1 : 0)];
                    unsigned int hi = bytes[offset + (utf16be ? 0 : 1)];
                    text[i] = static_cast<wchar_t>(lo | (hi << 8));
                }
                text[units] = L'\0';
            }
        }
    } else {
        bool bom = size >= 3 && std::memcmp(bytes.get(), "\xef\xbb\xbf", 3) == 0;
        std::size_t skip = bom ? 3 : 0;
        int count = static_cast<int>(size - skip);
        const char *start = reinterpret_cast<const char *>(bytes.get()) + skip;
        text.reset(new (std::nothrow) wchar_t[size + 1]);
        if (text) {
            int units = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                            start, count, text.get(), count);
            if (units == 0 && !bom) {
                units = MultiByteToWideChar(CP_ACP, 0, start, count, text.get(), count);
            }
            text[units] = L'\0';
        }
    }

    return text;
}

static wchar_t *trim_ini_space(wchar_t *text)
{
    text += std::wcsspn(text, L" \t");
    std::size_t length = std::wcslen(text);
    while (length > 0 && (text[length - 1] == L' ' || text[length - 1] == L'\t')) {
        text[--length] = L'\0';
    }
    return text;
}

static const wchar_t *game_title(wchar_t *ini)
{
    bool in_rpg_rt = false;
    const wchar_t *fallback = nullptr;
    bool before_section = true;
    wchar_t *next = ini;

    while (next && *next) {
        wchar_t *line = next;
        next = std::wcspbrk(line, L"\r\n");
        if (next) {
            *next++ = L'\0';
            next += std::wcsspn(next, L"\r\n");
        }
        line = trim_ini_space(line);

        if (*line == L'[') {
            wchar_t *end = std::wcschr(line, L']');
            if (end) {
                *end = L'\0';
                before_section = false;
                in_rpg_rt = _wcsicmp(trim_ini_space(line + 1), L"RPG_RT") == 0;
            }
            continue;
        }
        if ((!in_rpg_rt && !before_section) || *line == L';' || *line == L'#') {
            continue;
        }

        wchar_t *equals = std::wcschr(line, L'=');
        if (!equals) {
            continue;
        }
        *equals = L'\0';
        if (_wcsicmp(trim_ini_space(line), L"GameTitle") != 0) {
            continue;
        }

        wchar_t *title = trim_ini_space(equals + 1);
        std::size_t length = std::wcslen(title);
        if (length >= 2 && (title[0] == L'"' || title[0] == L'\'') &&
            title[length - 1] == title[0]) {
            title[length - 1] = L'\0';
            title = trim_ini_space(title + 1);
        }
        if (in_rpg_rt) {
            return *title ? title : L"Unknown";
        }
        if (!fallback && *title) {
            fallback = title;
        }
    }
    return fallback ? fallback : L"Unknown";
}

static bool print_game_title(const wchar_t *title)
{
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode;
    if (GetConsoleMode(output, &mode)) {
        DWORD written;
        DWORD length = static_cast<DWORD>(std::wcslen(title));
        return WriteConsoleW(output, L"Game: ", 6, &written, nullptr) && written == 6 &&
               WriteConsoleW(output, title, length, &written, nullptr) && written == length &&
               WriteConsoleW(output, L"\r\n", 2, &written, nullptr) && written == 2;
    }

    // Keep redirected titles consistent across Windows code pages

    int size = WideCharToMultiByte(CP_UTF8, 0, title, -1, nullptr, 0, nullptr, nullptr);
    if (size == 0) {
        return false;
    }
    std::unique_ptr<char[]> utf8(new (std::nothrow) char[size]);
    if (!utf8) {
        return false;
    }
    return WideCharToMultiByte(CP_UTF8, 0, title, -1, utf8.get(), size, nullptr, nullptr) &&
           std::printf("Game: %s\n", utf8.get()) >= 0;
}


int main(int argc, char **argv)
{
    bool no_pause = argc == 2 && std::strcmp(argv[1], "--no-pause") == 0;
    if (argc != 1 && !no_pause) {
        std::fputs("RPG Maker 2000/2003 Game Hasher\n"
              "Usage: RPGMakerGameHash.exe [--no-pause]\n"
              "Run this program from the directory containing RPG_RT.ldb, RPG_RT.lmt, and the maps.\n", stderr);
        return 2;
    }

    std::vector<GameFile> files;
    unsigned char digest[16];
    bool ok = find_game_files(files) && game_md5(files, digest);

    if (ok) {

        // A title edit should leave the game hash unchanged

        auto ini = read_game_ini();
        ok = print_game_title(game_title(ini.get()));
        if (ok) {
            std::fputs("Hash: ", stdout);
            for (std::size_t i = 0; i < sizeof(digest); ++i) {
                std::printf("%02x", static_cast<unsigned int>(digest[i]));
            }
            std::putchar('\n');
            ok = std::fflush(stdout) != EOF;
        }
        if (!ok) {
            std::fputs("Could not display the result.\n", stderr);
        }
    }

    // Keep the output visible when the user launches the program from Explorer

    DWORD processes[2], mode;
    if (!no_pause && GetConsoleProcessList(processes, 2) == 1 &&
        GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) &&
        GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &mode)) {
        std::fputs("\nPress Enter to exit...", stderr);
        std::fflush(stderr);
        (void)std::getchar();
    }
    return ok ? 0 : 1;
}

