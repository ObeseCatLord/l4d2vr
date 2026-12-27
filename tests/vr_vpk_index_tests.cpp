// 2.0.16 (review 2.0.15 B5): the one-pass VPK directory reader.
#include "../L4D2VR/vr_vpk_index.h"
#include <cstdio>
#include <vector>

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace
{
    void Text(std::string& out, const char* text) { out.append(text); out.push_back('\0'); }
    void U16(std::string& out, unsigned v) { out.push_back(static_cast<char>(v & 0xffu)); out.push_back(static_cast<char>((v >> 8) & 0xffu)); }
    void U32(std::string& out, unsigned v) { U16(out, v & 0xffffu); U16(out, v >> 16); }
    void File(std::string& out, const char* name, const std::string& preload, unsigned archive, unsigned offset, unsigned length)
    {
        Text(out, name);
        U32(out, 0u);
        U16(out, static_cast<unsigned>(preload.size()));
        U16(out, archive);
        U32(out, offset);
        U32(out, length);
        U16(out, 0xffffu);
        out += preload;
    }
}

int main()
{
    std::string tree;
    Text(tree, "txt");
    Text(tree, "Scripts");
    File(tree, "Weapon_Rifle", "ab", 3u, 100u, 7u);
    File(tree, "weapon_smg", "", l4d2vr_vpk::kInDirectoryFile, 5u, 9u);
    Text(tree, "");
    Text(tree, "resource/ui");
    File(tree, "hud", "", 0u, 0u, 1u);
    Text(tree, "");
    Text(tree, "");
    Text(tree, "vmt");
    Text(tree, "materials\\vgui");
    File(tree, "x", "", 0u, 0u, 1u);
    Text(tree, "");
    Text(tree, "");
    Text(tree, "");

    std::string file;
    U32(file, l4d2vr_vpk::kSignature);
    U32(file, 1u);
    U32(file, static_cast<unsigned>(tree.size()));
    l4d2vr_vpk::Header header{};
    CHECK(l4d2vr_vpk::ReadHeader(file.data(), file.size(), header) && header.treeBytes == tree.size());
    CHECK(!l4d2vr_vpk::ReadHeader(file.data(), 11u, header));
    CHECK(!l4d2vr_vpk::ReadHeader(nullptr, 0u, header));
    std::string version2 = file;
    version2[4] = 2;
    CHECK(!l4d2vr_vpk::ReadHeader(version2.data(), version2.size(), header));

    std::vector<l4d2vr_vpk::Entry> found;
    int folders = 0;
    const auto want = [&](const std::string& folder) { ++folders; return folder == "scripts"; };
    const auto take = [&](const l4d2vr_vpk::Entry& e) { found.push_back(e); };
    CHECK(l4d2vr_vpk::ForEachEntry(tree.data(), tree.size(), want, take));
    CHECK(folders == 3 && found.size() == 2u);
    if (found.size() == 2u)
    {
        CHECK(found[0].path == "scripts/weapon_rifle.txt" && found[0].preload == "ab" && found[0].archive == 3u &&
            found[0].offset == 100u && found[0].length == 7u);
        CHECK(found[1].path == "scripts/weapon_smg.txt" && found[1].archive == l4d2vr_vpk::kInDirectoryFile &&
            found[1].offset == 5u && found[1].length == 9u);
    }
    // A damaged directory (cut anywhere) is reported and never read past its end.
    for (std::size_t cut = 0; cut < tree.size(); ++cut)
    {
        const std::vector<char> part(tree.begin(), tree.begin() + static_cast<std::ptrdiff_t>(cut));
        CHECK(!l4d2vr_vpk::ForEachEntry(part.data(), part.size(), [](const std::string&) { return true; },
            [](const l4d2vr_vpk::Entry&) {}));
    }
    CHECK(l4d2vr_vpk::NormalizePath("\\Scripts\\A.TXT") == "scripts/a.txt" && l4d2vr_vpk::NormalizePath("./x") == "x");
    if (g_failures == 0)
        std::printf("vr_vpk_index_tests: all passed\n");
    return g_failures == 0 ? 0 : 1;
}
