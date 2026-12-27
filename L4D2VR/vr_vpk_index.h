#pragma once

// Reads the directory of a VPK (version 1, Left 4 Dead 2) in one pass and
// reports the entries a caller wants (2.0.16, review 2.0.15 B5: 18 weapon
// scripts used to parse every addon's whole directory 18 times, character by
// character, on the game thread). std-only, bounds checked, unit tested.
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace l4d2vr_vpk
{
    constexpr std::uint32_t kSignature = 0x55AA1234u;
    constexpr std::size_t kHeaderBytes = 12u;
    constexpr std::uint16_t kInDirectoryFile = 0x7FFFu;

    struct Header { std::uint32_t treeBytes = 0u; };
    struct Entry
    {
        std::string path;            // normalized: lower case, forward slashes
        std::string preload;         // the first bytes, kept in the directory
        std::uint16_t archive = 0u;  // kInDirectoryFile: behind the tree
        std::uint32_t offset = 0u;
        std::uint32_t length = 0u;
    };

    inline std::uint32_t ReadU32(const char* p)
    {
        std::uint32_t v = 0u;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }
    inline std::uint16_t ReadU16(const char* p)
    {
        std::uint16_t v = 0u;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }

    inline bool ReadHeader(const char* data, std::size_t size, Header& out)
    {
        if (!data || size < kHeaderBytes || ReadU32(data) != kSignature || ReadU32(data + 4) != 1u)
            return false;
        out.treeBytes = ReadU32(data + 8);
        return true;
    }

    inline std::string NormalizePath(const std::string& in)
    {
        std::string out;
        out.reserve(in.size());
        for (const char c : in)
        {
            const char n = c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (out.empty() && (n == '/' || n == '.'))
                continue;
            out.push_back(n);
        }
        return out;
    }

    // tree: the bytes after the header. wantDirectory(normalized directory)
    // skips whole folders cheaply; found(Entry) gets every entry in the rest.
    // False when the tree is damaged (the entries before the damage count).
    template <class WantDirectory, class Found>
    bool ForEachEntry(const char* tree, std::size_t size, WantDirectory wantDirectory, Found found)
    {
        std::size_t at = 0;
        const auto text = [&](const char*& begin, std::size_t& length) -> bool
        {
            begin = tree + at;
            const void* const end = at < size ? std::memchr(tree + at, 0, size - at) : nullptr;
            if (!end)
                return false;
            length = static_cast<std::size_t>(static_cast<const char*>(end) - begin);
            at += length + 1;
            return true;
        };
        for (;;)
        {
            const char* extension = nullptr;
            std::size_t extensionLength = 0;
            if (!text(extension, extensionLength))
                return false;
            if (extensionLength == 0)
                return true;
            for (;;)
            {
                const char* directory = nullptr;
                std::size_t directoryLength = 0;
                if (!text(directory, directoryLength))
                    return false;
                if (directoryLength == 0)
                    break;
                const std::string folder = NormalizePath(std::string(directory, directoryLength));
                const bool wanted = wantDirectory(folder);
                for (;;)
                {
                    const char* name = nullptr;
                    std::size_t nameLength = 0;
                    if (!text(name, nameLength))
                        return false;
                    if (nameLength == 0)
                        break;
                    // crc 4, preload 2, archive 2, offset 4, length 4, terminator 2
                    if (size - at < 18u)
                        return false;
                    const char* const fields = tree + at;
                    const std::uint16_t preload = ReadU16(fields + 4);
                    at += 18u;
                    if (size - at < preload)
                        return false;
                    if (wanted)
                    {
                        Entry e{};
                        e.path = NormalizePath(folder + "/" + std::string(name, nameLength) + "." +
                            std::string(extension, extensionLength));
                        e.preload.assign(tree + at, preload);
                        e.archive = ReadU16(fields + 6);
                        e.offset = ReadU32(fields + 8);
                        e.length = ReadU32(fields + 12);
                        found(e);
                    }
                    at += preload;
                }
            }
        }
    }
}
