# RPG Maker 2000/2003 Game Hasher

A small Windows CLI tool I made to demonstrate how RPG Maker 2000 and 2003 games are hashed and identified in my EasyRPG + RetroAchievements integration.

## Building on Windows

You'll need a 64-bit MinGW-w64 setup with `g++` (supporting C++17). Open your terminal in the same folder as `RPGMakerGameHash.cpp` and run:

```powershell
g++ -std=c++17 -O2 -Wall -Wextra -static RPGMakerGameHash.cpp -o RPGMakerGameHash.exe -lbcrypt

```

This compiles `RPGMakerGameHash.exe` right into the folder, it just uses Windows' built-in BCrypt API to handle the MD5 hashing.

## Example

Running it inside the folder for vgperson's English translation of *Ib* (v1.07) gives:

```text
Game: Ib
Hash: d3233e1bb510d20288ae978756db9cb9
```

The `Game:` line simply grabs `GameTitle` from `RPG_RT.ini` (or falls back to `Unknown` if it's missing). 
The program reads `RPG_RT.ini` only to display the game title, editing or removing the file leaves the hash unchanged.

## How the hash is calculated

1. Grab `RPG_RT.ldb`, `RPG_RT.lmt`, and all `Map*.lmu` files in the current directory (both `RPG_RT` files and at least one map must be present).
2. Convert any uppercase ASCII letters (`A-Z`) in those filenames to lowercase, encode them as UTF-8, and sort the files alphabetically by those raw filename bytes.
3. Feed each file into a single MD5 stream in that exact order, formatted like this:

```text
UTF-8 filename | null byte (0x00) | file size (8-byte little-endian) | raw file bytes
```

4. Output the resulting MD5 hash as a 32-character lowercase hex string.

For `RPG_RT.lmt`, the program creates a simplified payload containing only the essentials: starting positions (map ID, X, and Y) for the player and vehicles, map and area IDs, types, parent IDs, and bounds, plus save/escape/teleport permissions, encounter groups, and each map’s encounter rate. It then saves the size of this trimmed payload into the record.
