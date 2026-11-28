// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// w2k48-import: the first step of "turn the user's own PCSA00015 dump into build/game/eboot.elf + the asset
// archives". It is built from a few Vita3K sources (see CMakeLists.txt: miniz for zips, packages/src/sce_utils.cpp
// for the SELF check, libfat16 which sce_utils links) and never touches the user's files except to read them.
//
//   w2k48-import --out DIR --expect FILE --game PATH [--game PATH ...]
//
// PATH is, in any combination that makes sense:
//   - a zip (or .vpk) of the game, the 01.04 patch or the DLC: told apart by the PARAM.SFO inside, never by its name;
//     a zip may hold several contents (the DLC zip holds DLC1, DLC2 and an NP pass);
//   - a Vita3K data directory (or its ux0): ux0/app/PCSA00015, ux0/patch/PCSA00015, ux0/addcont/PCSA00015/*;
//   - a directory of zips; a directory with eboot.elf and data/; a loose eboot.elf and a data directory.
//
// Zip contents are installed into the same ux0 layout Vita3K's installer uses (app -> ux0/app/<TITLE_ID>,
// patch "gp" -> ux0/patch/<TITLE_ID>, DLC "ac" -> ux0/addcont/<TITLE_ID>/<CONTENT_ID minus 20 chars>), but only the
// members the import needs, under DIR/stage. Then:
//   1. the eboot is chosen (mai_moe/eboot_origin.bin, patch before app, else eboot.bin), turned into an ELF
//      (Vita3K's decrypt_fself refuses an encrypted SELF; a plain FSELF is unpacked here) and its sha256 is checked
//      against the one in --expect, BEFORE any large file is read: the wrong game version fails here, early;
//   2. DIR/eboot.elf and DIR/sources.txt are written. sources.txt names, in the order they must be applied, the
//      psarc archives ("layer PATH", then "dlc PATH") or a ready asset tree ("tree PATH"); tools/setup_game.py
//      extracts and validates them.
//
// Exit 0 on success, 1 on any error (with a message that says what to do).
#include <packages/sce_types.h>
#include <self.h>

#include <miniz.h>
#include <openssl/evp.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace stdfs = std::filesystem;

// util/fs_utils.cpp pulls in SDL3 for this one function; sce_utils.cpp only logs with it.
std::string fs_utils::path_to_utf8(const fs::path &path) {
    return path.string();
}

static const char *TITLE = "PCSA00015";

[[noreturn]] static void fail(const std::string &msg) {
    fprintf(stderr, "w2k48-import: error: %s\n", msg.c_str());
    exit(1);
}
static void note(const std::string &msg) {
    printf("w2k48-import: %s\n", msg.c_str());
    fflush(stdout);
}

static std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}
static bool ends_with_ci(const std::string &s, const std::string &suffix) {
    return s.size() >= suffix.size() && lower(s.substr(s.size() - suffix.size())) == lower(suffix);
}

static std::string sha256_hex(const uint8_t *data, size_t n) {
    uint8_t md[EVP_MAX_MD_SIZE];
    unsigned len = 0;
    EVP_Digest(data, n, md, &len, EVP_sha256(), nullptr);
    char buf[3];
    std::string out;
    for (unsigned i = 0; i < len; i++) {
        snprintf(buf, sizeof buf, "%02x", md[i]);
        out += buf;
    }
    return out;
}

static std::vector<uint8_t> read_file(const stdfs::path &p) {
    std::ifstream f(p, std::ios::binary);
    if (!f)
        fail("cannot read " + p.string());
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// ----------------------------------------------------------------------------- PARAM.SFO
struct Sfo {
    std::map<std::string, std::string> str;
    bool ok = false;
};
static Sfo parse_sfo(const std::vector<uint8_t> &b) {
    Sfo s;
    if (b.size() < 20 || memcmp(b.data(), "\0PSF", 4) != 0)
        return s;
    uint32_t kt, dt, n;
    memcpy(&kt, &b[8], 4);
    memcpy(&dt, &b[12], 4);
    memcpy(&n, &b[16], 4);
    for (uint32_t i = 0; i < n; i++) {
        size_t e = 20 + size_t(i) * 16;
        if (e + 16 > b.size())
            return s;
        uint16_t ko, fmt;
        uint32_t len, mx, doff;
        memcpy(&ko, &b[e], 2);
        memcpy(&fmt, &b[e + 2], 2);
        memcpy(&len, &b[e + 4], 4);
        memcpy(&mx, &b[e + 8], 4);
        memcpy(&doff, &b[e + 12], 4);
        if (kt + ko >= b.size() || dt + doff + len > b.size())
            return s;
        std::string key(reinterpret_cast<const char *>(&b[kt + ko]));
        if (fmt == 0x204 || fmt == 0x4)
            s.str[key] = std::string(reinterpret_cast<const char *>(&b[dt + doff]), strnlen(reinterpret_cast<const char *>(&b[dt + doff]), len));
    }
    s.ok = true;
    return s;
}

// ----------------------------------------------------------------------------- contents
struct ZipFile {
    std::string path;
    mz_zip_archive za{};
    std::map<std::string, mz_uint> by_lower; // lower-case member name -> index
    std::map<std::string, std::string> real_name; // lower -> original
    ~ZipFile() { mz_zip_reader_end(&za); }
};

struct Content {
    std::string kind; // "app", "patch", "ac"
    std::string appver, cid, origin;
    std::shared_ptr<ZipFile> zip; // zip source ...
    std::string root; // ... with this member prefix (lower case compare), or
    stdfs::path dir; // a directory source
    std::vector<std::string> rels; // every file below the content, relative, '/' separated

    bool has(const std::string &rel) const {
        for (auto &r : rels)
            if (lower(r) == lower(rel))
                return true;
        return false;
    }
    std::string find(const std::string &rel) const {
        for (auto &r : rels)
            if (lower(r) == lower(rel))
                return r;
        return {};
    }
    std::string label() const {
        return kind + " " + origin + (appver.empty() ? "" : " (APP_VER " + appver + ")");
    }
};

static std::string stage_dir; // DIR/stage

static std::vector<uint8_t> zip_read(Content &c, const std::string &rel) {
    ZipFile &z = *c.zip;
    auto it = z.by_lower.find(lower(c.root + rel));
    if (it == z.by_lower.end())
        fail("internal: " + rel + " not in " + z.path);
    size_t n = 0;
    void *p = mz_zip_reader_extract_to_heap(&z.za, it->second, &n, 0);
    if (!p)
        fail("cannot extract " + rel + " from " + z.path + ": " + mz_zip_get_error_string(mz_zip_get_last_error(&z.za)));
    std::vector<uint8_t> v(static_cast<uint8_t *>(p), static_cast<uint8_t *>(p) + n);
    mz_free(p);
    return v;
}

// A readable path for the file: in place for a directory source, installed into the stage (Vita3K's ux0 layout) for a zip.
static stdfs::path materialize(Content &c, const std::string &rel_in) {
    std::string rel = c.find(rel_in);
    if (rel.empty())
        fail("internal: " + rel_in + " not in " + c.origin);
    if (!c.zip)
        return c.dir / rel;
    stdfs::path base = stdfs::path(stage_dir) / "ux0" / (c.kind == "app" ? "app" : c.kind == "patch" ? "patch" : "addcont") / TITLE;
    if (c.kind == "ac")
        base /= c.cid;
    stdfs::path dest = base / rel;
    if (stdfs::exists(dest))
        return dest;
    stdfs::create_directories(dest.parent_path());
    ZipFile &z = *c.zip;
    auto it = z.by_lower.find(lower(c.root + rel));
    if (!mz_zip_reader_extract_to_file(&z.za, it->second, dest.string().c_str(), 0))
        fail("cannot extract " + rel + " from " + z.path + " to " + dest.string() + ": " + mz_zip_get_error_string(mz_zip_get_last_error(&z.za)));
    return dest;
}

static std::vector<std::shared_ptr<ZipFile>> zips;
static std::vector<Content> contents;
static std::vector<std::string> loose_elfs, loose_trees;

static std::string cid_tail(const std::string &content_id) {
    // Vita3K: emuenv.app_info.app_content_id.substr(20) for DLC ("EP9000-PCSA00015_00-DLC1W2048PACKAGE")
    return content_id.size() > 20 ? content_id.substr(20) : content_id;
}

static std::string kind_of(const std::string &category) {
    if (category == "gd")
        return "app";
    if (category == "ac")
        return "ac";
    if (category.find("gp") != std::string::npos)
        return "patch";
    return "";
}

static void add_content(Content c, const Sfo &sfo) {
    auto g = [&](const char *k) { return sfo.str.count(k) ? sfo.str.at(k) : std::string(); };
    if (g("TITLE_ID") != TITLE)
        return;
    c.kind = kind_of(g("CATEGORY"));
    if (c.kind.empty())
        return;
    c.appver = g("APP_VER");
    c.cid = cid_tail(g("CONTENT_ID"));
    contents.push_back(std::move(c));
}

static void add_zip(const std::string &path) {
    auto z = std::make_shared<ZipFile>();
    z->path = path;
    if (!mz_zip_reader_init_file(&z->za, path.c_str(), 0))
        return; // not a zip: ignored by the caller's classification
    mz_uint n = mz_zip_reader_get_num_files(&z->za);
    std::vector<std::string> names;
    for (mz_uint i = 0; i < n; i++) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&z->za, i, &st) || mz_zip_reader_is_file_a_directory(&z->za, i))
            continue;
        z->by_lower[lower(st.m_filename)] = i;
        names.push_back(st.m_filename);
    }
    zips.push_back(z);
    const std::string sfo_tail = "sce_sys/param.sfo";
    size_t before = contents.size();
    for (auto &nm : names) {
        if (!ends_with_ci(nm, sfo_tail))
            continue;
        std::string root = nm.substr(0, nm.size() - sfo_tail.size());
        if (!root.empty() && root.back() != '/')
            continue;
        Content c;
        c.zip = z;
        c.root = root;
        c.origin = stdfs::path(path).filename().string();
        Sfo sfo = parse_sfo(zip_read(c, "sce_sys/param.sfo"));
        if (!sfo.ok)
            continue;
        for (auto &m : names)
            if (lower(m).compare(0, root.size(), lower(root)) == 0)
                c.rels.push_back(m.substr(root.size()));
        add_content(std::move(c), sfo);
    }
    if (contents.size() == before)
        note(path + ": a zip without PARAM.SFO of " + TITLE + " (ignored)");
}

static std::vector<std::string> list_files(const stdfs::path &dir) {
    std::vector<std::string> out;
    std::error_code ec;
    for (stdfs::recursive_directory_iterator it(dir, stdfs::directory_options::skip_permission_denied, ec), end; it != end; it.increment(ec)) {
        if (ec)
            break;
        if (it->is_regular_file(ec))
            out.push_back(stdfs::relative(it->path(), dir).generic_string());
    }
    return out;
}

static void add_dir_content(const stdfs::path &d, const std::string &origin) {
    stdfs::path sfop = d / "sce_sys" / "param.sfo";
    if (!stdfs::exists(sfop))
        return;
    Content c;
    c.dir = d;
    c.origin = origin;
    c.rels = list_files(d);
    add_content(std::move(c), parse_sfo(read_file(sfop)));
}

static bool add_ux0(const stdfs::path &ux0, const std::string &origin) {
    bool any = false;
    for (const char *sub : {"app", "patch"}) {
        stdfs::path d = ux0 / sub / TITLE;
        if (stdfs::is_directory(d)) {
            size_t b = contents.size();
            add_dir_content(d, origin + "/" + sub + "/" + TITLE);
            any |= contents.size() > b;
        }
    }
    stdfs::path ac = ux0 / "addcont" / TITLE;
    if (stdfs::is_directory(ac)) {
        std::vector<stdfs::path> subs;
        for (auto &e : stdfs::directory_iterator(ac))
            if (e.is_directory())
                subs.push_back(e.path());
        std::sort(subs.begin(), subs.end());
        for (auto &s : subs) {
            size_t b = contents.size();
            add_dir_content(s, origin + "/addcont/" + TITLE + "/" + s.filename().string());
            any |= contents.size() > b;
        }
    }
    return any;
}

static void add_path(const std::string &arg) {
    stdfs::path p(arg);
    std::error_code ec;
    if (!stdfs::exists(p, ec))
        fail("not found: " + arg);
    if (stdfs::is_regular_file(p)) {
        if (p.filename() == "eboot.elf") {
            loose_elfs.push_back(p.string());
            return;
        }
        size_t before = zips.size();
        add_zip(p.string());
        if (zips.size() == before)
            fail(arg + " is not a zip/vpk archive (a .pkg install is not supported: install it with Vita3K and pass its data directory)");
        return;
    }
    if (!stdfs::is_directory(p))
        fail("not a file or directory: " + arg);
    // Vita3K data dir, or its ux0
    if (add_ux0(p / "ux0", p.string() + "/ux0") || add_ux0(p, p.string()))
        return;
    // a ready game tree: eboot.elf and data/
    if (stdfs::is_directory(p / "data") || p.filename() == "data") {
        loose_trees.push_back((p.filename() == "data" ? p : p / "data").string());
        if (stdfs::exists(p / "eboot.elf"))
            loose_elfs.push_back((p / "eboot.elf").string());
        return;
    }
    // a directory of zips
    std::vector<stdfs::path> found;
    for (auto &e : stdfs::directory_iterator(p))
        if (e.is_regular_file() && (ends_with_ci(e.path().string(), ".zip") || ends_with_ci(e.path().string(), ".vpk")))
            found.push_back(e.path());
    std::sort(found.begin(), found.end());
    size_t before = contents.size();
    for (auto &f : found)
        add_zip(f.string());
    if (contents.size() == before)
        fail(arg + " holds no " + std::string(TITLE) + " content: expected a Vita3K data directory (ux0/app/" + TITLE + "), zips of the game, patch and DLC, or eboot.elf and data/");
}

// ----------------------------------------------------------------------------- the eboot
static std::string expected_sha(const std::string &file) {
    std::ifstream f(file);
    if (!f)
        fail("cannot read " + file);
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream is(line);
        std::string a, b;
        is >> a >> b;
        if (b == "eboot.elf" && a.size() == 64)
            return a;
    }
    fail(file + " has no eboot.elf line");
}

// A plain FSELF (what Vita3K's decrypt_fself hands back unchanged) -> the ELF: every segment at its p_offset,
// p_paddr 0, deflated segments inflated, e_type ET_EXEC. The same bytes tools/decrypt_self.py --elf wrote.
static std::vector<uint8_t> self_to_elf(const std::vector<uint8_t> &self, const std::string &what) {
    if (self.size() < sizeof(SCE_header))
        fail(what + " is too small to be a SELF");
    std::vector<uint8_t> dec = decrypt_fself(self, std::array<uint8_t, 16>{}.data());
    if (dec.empty())
        fail(what + " is an encrypted or invalid SELF. This tool handles only the plain FSELF of a dump (mai_moe/eboot_origin.bin); an encrypted eboot needs a licence it does not have");
    SCE_header h;
    memcpy(&h, self.data(), sizeof h);
    if (h.elf_offset + 52 > self.size() || h.phdr_offset > self.size() || h.section_info_offset > self.size())
        fail(what + ": the SELF header points outside the file");
    const uint8_t *eh = &self[h.elf_offset];
    uint16_t e_phnum;
    uint32_t e_phoff;
    memcpy(&e_phnum, eh + 44, 2);
    memcpy(&e_phoff, eh + 28, 4);
    struct Ph {
        uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
    };
    if (h.phdr_offset + size_t(e_phnum) * 32 > self.size() || h.section_info_offset + size_t(e_phnum) * 32 > self.size())
        fail(what + ": the SELF program headers point outside the file");
    std::vector<Ph> ph(e_phnum);
    memcpy(ph.data(), &self[h.phdr_offset], e_phnum * sizeof(Ph));
    size_t elf_size = 52;
    for (auto &p : ph)
        elf_size = std::max<size_t>(elf_size, size_t(p.offset) + p.filesz);
    if (e_phoff + size_t(e_phnum) * 32 > elf_size)
        elf_size = e_phoff + size_t(e_phnum) * 32;
    std::vector<uint8_t> elf(elf_size, 0);
    memcpy(elf.data(), eh, 52);
    for (int i = 0; i < e_phnum; i++) {
        Ph q = ph[i];
        q.paddr = 0;
        memcpy(&elf[e_phoff + i * 32], &q, 32);
    }
    for (int i = 0; i < e_phnum; i++) {
        if (ph[i].filesz == 0)
            continue;
        segment_info si;
        memcpy(&si, &self[h.section_info_offset + i * sizeof(segment_info)], sizeof si);
        if (si.encryption != 2)
            fail(what + ": segment " + std::to_string(i) + " is encrypted");
        uint64_t on_disk = si.length ? si.length : ph[i].filesz;
        if (si.offset + on_disk > self.size())
            fail(what + ": segment " + std::to_string(i) + " lies outside the file");
        if (si.compression == 2) {
            mz_ulong out = ph[i].filesz;
            int rc = mz_uncompress(&elf[ph[i].offset], &out, &self[si.offset], mz_ulong(on_disk));
            if (rc != MZ_OK || out != ph[i].filesz)
                fail(what + ": segment " + std::to_string(i) + " does not inflate to its size");
        } else {
            if (on_disk != ph[i].filesz)
                fail(what + ": segment " + std::to_string(i) + " has the wrong stored size");
            memcpy(&elf[ph[i].offset], &self[si.offset], on_disk);
        }
    }
    uint16_t et = 2; // ET_EXEC
    memcpy(&elf[16], &et, 2);
    return elf;
}

static void write_file(const stdfs::path &p, const std::vector<uint8_t> &d) {
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char *>(d.data()), std::streamsize(d.size()));
    if (!f)
        fail("cannot write " + p.string());
}

int main(int argc, char **argv) {
    std::string out, expect;
    std::vector<std::string> games;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if ((a == "--out" || a == "--expect" || a == "--game") && i + 1 < argc) {
            (a == "--out" ? out : a == "--expect" ? expect : games.emplace_back()) = argv[++i];
        } else {
            fail("usage: w2k48-import --out DIR --expect eboot.sha256 --game PATH [--game PATH ...]");
        }
    }
    if (out.empty() || expect.empty() || games.empty())
        fail("usage: w2k48-import --out DIR --expect eboot.sha256 --game PATH [--game PATH ...]");
    const std::string want = expected_sha(expect);
    stdfs::create_directories(out);
    stage_dir = (stdfs::path(out) / "stage").string();
    for (auto &g : games)
        add_path(g);

    std::vector<uint8_t> elf;
    std::string elf_from;
    // ---- the eboot, before any large file
    if (!loose_elfs.empty() || !loose_trees.empty()) {
        if (!contents.empty() || loose_elfs.size() != 1 || loose_trees.size() != 1)
            fail("give either archives / a Vita3K data directory, or one eboot.elf together with one data/ directory, not a mix");
        elf = read_file(loose_elfs[0]);
        elf_from = loose_elfs[0];
        if (elf.size() < 52 || memcmp(elf.data(), "\x7f"
                                                   "ELF",
                                  4) != 0)
            fail(elf_from + " is not an ELF file");
    } else {
        std::set<std::string> seen;
        std::string app_ver, patch_ver, app_origin, patch_origin;
        for (auto &c : contents) {
            if (c.kind == "ac")
                continue;
            if (!seen.insert(c.kind).second)
                fail("two " + std::string(c.kind == "app" ? "base game" : "patch") + " contents were given (" + (c.kind == "app" ? app_origin : patch_origin) + " and " + c.origin + "): give one of each");
            (c.kind == "app" ? app_ver : patch_ver) = c.appver;
            (c.kind == "app" ? app_origin : patch_origin) = c.origin;
        }
        if (!seen.count("app") && !seen.count("patch"))
            fail("no base game or patch content of " + std::string(TITLE) + " among the inputs (only DLC?)");
        // candidate order: patch before app; mai_moe/eboot_origin.bin before eboot.bin
        Content *pick = nullptr;
        std::string rel;
        for (const char *want_rel : {"mai_moe/eboot_origin.bin", "eboot.bin"})
            for (const char *kind : {"patch", "app"})
                for (auto &c : contents)
                    if (!pick && c.kind == kind && c.has(want_rel)) {
                        pick = &c;
                        rel = want_rel;
                    }
        if (!pick)
            fail("no eboot found (mai_moe/eboot_origin.bin or eboot.bin) in the base game or patch content");
        stdfs::path src = materialize(*pick, rel);
        note("eboot: " + rel + " from " + pick->label());
        elf = self_to_elf(read_file(src), pick->origin + ":" + rel);
        elf_from = pick->origin + ":" + rel;
        std::string got = sha256_hex(elf.data(), elf.size());
        if (got != want) {
            std::string msg = "the game's eboot is not the one this project is built for (PCSA00015, APP_VER 01.04).\n"
                              "  decrypted ELF of " + rel + " in " + pick->origin + ": sha256 " + got + "\n"
                              "  expected (data/eboot.sha256):                  " + want + "\n";
            if (!seen.count("patch"))
                msg += "  The inputs hold the base game (APP_VER " + app_ver + ") and no patch: add the 01.04 update, PCSA00015_patch.zip (CATEGORY gp), to --game.";
            else
                msg += "  The inputs hold the base game (APP_VER " + app_ver + ") and a patch (APP_VER " + patch_ver + "), but the eboot is still a different build: only APP_VER 01.04 with the patch's mai_moe/eboot_origin.bin is supported.";
            fail(msg);
        }
    }
    if (!loose_elfs.empty() && sha256_hex(elf.data(), elf.size()) != want)
        fail(elf_from + " is not the supported eboot (PCSA00015, APP_VER 01.04): sha256 " + sha256_hex(elf.data(), elf.size()) + ", expected " + want + " (data/eboot.sha256). Use the ELF made from the 01.04 patch's mai_moe/eboot_origin.bin");
    write_file(stdfs::path(out) / "eboot.elf", elf);
    note("eboot.elf: " + std::to_string(elf.size()) + " bytes, sha256 matches data/eboot.sha256 (APP_VER 01.04)");

    // ---- the assets: which archives, in which order
    std::ofstream src(stdfs::path(out) / "sources.txt");
    if (!loose_trees.empty()) {
        src << "tree " << stdfs::absolute(loose_trees[0]).string() << "\n";
    } else {
        std::map<std::string, std::string> layers; // lower file name -> path; patch overrides app
        bool have_dlc = false;
        for (const char *kind : {"app", "patch"})
            for (auto &c : contents) {
                if (c.kind != kind)
                    continue;
                for (auto &r : c.rels)
                    if (r.size() > 5 && lower(r).compare(0, 5, "psp2/") == 0 && ends_with_ci(r, ".psarc") && r.find('/', 5) == std::string::npos)
                        layers[lower(r.substr(5))] = materialize(c, r).string();
            }
        if (layers.empty())
            fail("no data archives (PSP2/data.psarc ...) in the base game or patch content");
        for (auto &kv : layers)
            src << "layer " << kv.second << "\n";
        std::vector<std::pair<std::string, std::string>> dlc;
        for (auto &c : contents)
            if (c.kind == "ac")
                for (auto &r : c.rels)
                    if (lower(r).compare(0, 5, "psp2/") == 0 && ends_with_ci(r, ".psarc") && r.find('/', 5) == std::string::npos)
                        dlc.emplace_back(c.cid + "/" + lower(r), materialize(c, r).string());
        std::sort(dlc.begin(), dlc.end());
        for (auto &kv : dlc) {
            src << "dlc " << kv.second << "\n";
            have_dlc = true;
        }
        if (!have_dlc)
            fail("no DLC content (ux0/addcont/" + std::string(TITLE) + "/*/PSP2/*.psarc, the PCSA00015_addc zip) among the inputs: the DLC tracks are part of the supported game");
    }
    src.close();
    note("sources.txt written");
    return 0;
}
