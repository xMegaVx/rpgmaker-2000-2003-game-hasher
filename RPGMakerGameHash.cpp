#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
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

    // The zero byte ends the name and the stored size tells a reader where the next record begins

    unsigned char size_bytes[8];
    std::uint64_t remaining = static_cast<std::uint64_t>(size.QuadPart);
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

    unsigned char buffer[64 * 1024];
    while (remaining > 0) {
        DWORD request = remaining < sizeof(buffer) ? static_cast<DWORD>(remaining) : static_cast<DWORD>(sizeof(buffer));
        DWORD read_bytes;
        if (!ReadFile(input, buffer, request, &read_bytes, nullptr)) {
            std::fprintf(stderr, "Could not read %s (Windows error %lu).\n", file->name, GetLastError());
            goto done;
        }
        if (read_bytes == 0) {
            std::fprintf(stderr, "%s ended before reaching the size reported when it was opened.\n",
                         file->name);
            goto done;
        }
        status = BCryptHashData(hash, buffer, read_bytes, 0);
        if (status < 0) {
            std::fprintf(stderr, "Could not hash the contents of %s (BCrypt status 0x%08lX).\n",
                         file->name, static_cast<unsigned long>(status));
            goto done;
        }
        remaining -= read_bytes;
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

