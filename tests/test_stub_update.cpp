#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <windows.h>

#include <winioctl.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

#include "journal.h"
#include "lwi/container.h"
#include "lwi/pe_layout.h"
#include "lwi/win_file.h"
#include "ops.h"

using namespace lwi;
using namespace lwi::stub;

// Updates over an older install, and what becomes of the files that were there
// before: dropped by the new version, saved as originals, or behind a link.
//
// Everything is written below the working directory, which under ctest is the
// build tree. The installs are real ones, so they write an uninstall entry;
// HKEY_CURRENT_USER is pointed at a hive file in the same place for that.

namespace
{

bool exists(const std::wstring& path)
{
    return GetFileAttributesW(long_path(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

void put(const std::wstring& path, const std::string& text = "x")
{
    REQUIRE(ensure_directory_exists(path.substr(0, path.find_last_of(L'\\'))).is_ok());
    REQUIRE(write_whole_file(path, std::vector<uint8_t>(text.begin(), text.end())).is_ok());
}

std::string get(const std::wstring& path)
{
    std::vector<uint8_t> data;
    if (!read_whole_file(path, data))
    {
        return "(missing)";
    }
    return {data.begin(), data.end()};
}

/// A junction, because creating one needs no administrator rights.
void make_junction(const std::wstring& link, const std::wstring& target)
{
    // The mount point form of REPARSE_DATA_BUFFER, which only the driver kit
    // declares.
    struct Header
    {
        DWORD tag;
        WORD data_length;
        WORD reserved;
        WORD substitute_offset;
        WORD substitute_length;
        WORD print_offset;
        WORD print_length;
    };
    static_assert(sizeof(Header) == 16);

    const std::wstring substitute = L"\\??\\" + target;
    const size_t substitute_bytes = substitute.size() * sizeof(wchar_t);
    const size_t names_bytes = substitute_bytes + 2 * sizeof(wchar_t);

    Header header{};
    header.tag = IO_REPARSE_TAG_MOUNT_POINT;
    header.data_length =
        static_cast<WORD>(sizeof(Header) - offsetof(Header, substitute_offset) + names_bytes);
    header.substitute_length = static_cast<WORD>(substitute_bytes);
    header.print_offset = static_cast<WORD>(substitute_bytes + sizeof(wchar_t));

    std::vector<uint8_t> buffer(sizeof(Header) + names_bytes, 0);
    std::memcpy(buffer.data(), &header, sizeof(header));
    std::memcpy(buffer.data() + sizeof(Header), substitute.data(), substitute_bytes);

    REQUIRE(ensure_directory_exists(link).is_ok());
    const HANDLE handle =
        CreateFileW(long_path(link).c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    REQUIRE(handle != INVALID_HANDLE_VALUE);
    DWORD returned = 0;
    const BOOL ok = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, buffer.data(),
                                    static_cast<DWORD>(buffer.size()), nullptr, 0, &returned,
                                    nullptr);
    CloseHandle(handle);
    REQUIRE(ok);
}

/// Holds a file so that it can be read and not replaced, as a running program
/// or a scanner does.
struct Held
{
    HANDLE handle;
    explicit Held(const std::wstring& path)
        : handle(CreateFileW(long_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, 0, nullptr))
    {
        REQUIRE(handle != INVALID_HANDLE_VALUE);
    }
    ~Held() { release(); }
    Held(const Held&) = delete;
    Held& operator=(const Held&) = delete;
    void release()
    {
        if (handle != INVALID_HANDLE_VALUE)
        {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }
};

struct Sandbox
{
    std::wstring base;
    std::wstring dir;
    std::wstring outside;
    HKEY hive = nullptr;

    Sandbox()
    {
        wchar_t cwd[MAX_PATH]{};
        const DWORD n = GetCurrentDirectoryW(MAX_PATH, cwd);
        REQUIRE(n > 0);
        REQUIRE(n < MAX_PATH);
        base = std::wstring(cwd) + L"\\lwi-update-" + std::to_wstring(GetCurrentProcessId());
        dir = base + L"\\Cutline";
        outside = base + L"\\outside";
        REQUIRE(ensure_directory_exists(base).is_ok());
        REQUIRE(RegLoadAppKeyW((base + L"\\user.hive").c_str(), &hive, KEY_ALL_ACCESS, 0, 0) ==
                ERROR_SUCCESS);
        REQUIRE(RegOverridePredefKey(HKEY_CURRENT_USER, hive) == ERROR_SUCCESS);
    }
    ~Sandbox()
    {
        RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        RegCloseKey(hive);
        remove_directory_tree(base);
    }
    Sandbox(const Sandbox&) = delete;
    Sandbox& operator=(const Sandbox&) = delete;

    /// Runs a real install of these files, each holding the version as text.
    Status install(const std::string& version, const std::vector<std::string>& files,
                   std::vector<std::string>* warnings = nullptr,
                   const std::wstring& product = L"Cutline") const
    {
        // The container has to sit behind an executable, and this one is at hand.
        std::wstring self;
        std::vector<uint8_t> image;
        PeLayout layout;
        REQUIRE(self_path(self).is_ok());
        REQUIRE(read_whole_file(self, image).is_ok());
        REQUIRE(pe_parse(image, layout).is_ok());
        image.resize(static_cast<size_t>(layout.payload_end));

        Config config;
        config.set("product.name", to_utf8(product));
        config.set("product.version", version);
        config.set("install.scope", "user");
        std::vector<uint8_t> blob;
        REQUIRE(config.encode(blob).is_ok());

        ContainerWriter writer;
        writer.set_config(blob);
        for (const std::string& file : files)
        {
            REQUIRE(writer.add_file(file, std::vector<uint8_t>(version.begin(), version.end()))
                        .is_ok());
        }
        std::vector<uint8_t> container;
        REQUIRE(writer.build(layout.payload_end, container).is_ok());
        image.insert(image.end(), container.begin(), container.end());

        ContainerReader reader;
        REQUIRE(reader.open(image).is_ok());
        return run_install(reader, config, plan_from_config(config, dir), nullptr, warnings);
    }

    [[nodiscard]] std::vector<std::string> uninstall() const
    {
        std::vector<std::string> warnings;
        bool failed = false;
        REQUIRE(run_uninstall(dir, &warnings, &failed).is_ok());
        // The exit code is this flag and the status, and nothing else.
        CHECK_FALSE(failed);
        REQUIRE(finish_uninstall(dir).is_ok());
        return warnings;
    }

    [[nodiscard]] size_t times_recorded(const std::wstring& file) const
    {
        InstallRecord record;
        REQUIRE(record.load(dir).is_ok());
        return static_cast<size_t>(std::count(record.files.begin(), record.files.end(), file));
    }
};

const std::vector<std::string> kOld = {".lw\\uninstall.exe", "cutline.exe", "old.dll",
                                       "plugins\\legacy\\codec.dll"};
const std::vector<std::string> kNew = {".lw\\uninstall.exe", "cutline.exe", "new.dll"};

/// An install that crashed after replacing cutline.exe.
void crash_after_replacing(const Sandbox& box)
{
    const std::wstring backup = Journal::backup_path_for(L"cutline.exe", 0);
    put(box.dir + L"\\cutline.exe", "half");
    put(box.dir + L"\\" + backup, "original");
    Journal journal;
    REQUIRE(journal.begin(box.dir).is_ok());
    REQUIRE(journal.record(JournalOp::FileReplaced, L"cutline.exe", backup).is_ok());
}

} // namespace

TEST_CASE("an updated install uninstalls to nothing and says nothing")
{
    const Sandbox box;
    REQUIRE(box.install("1", kOld).is_ok());
    REQUIRE(box.install("2", kNew).is_ok());

    // Dropped by the new version: still there, still recorded, once.
    CHECK(get(box.dir + L"\\old.dll") == "1");
    CHECK(box.times_recorded(L"old.dll") == 1);
    CHECK(box.times_recorded(L"plugins\\legacy\\codec.dll") == 1);
    CHECK(box.times_recorded(L"cutline.exe") == 1);
    CHECK(get(box.dir + L"\\cutline.exe") == "2");

    // And through a second update, which knows version 1 only from the record.
    REQUIRE(box.install("3", kNew).is_ok());
    CHECK(box.times_recorded(L"old.dll") == 1);

    // Forge's own leftovers go with its folder: a saved original an update could
    // not delete because it was running, and a folder whose originals were taken
    // out again.
    put(box.dir + L"\\.lw\\backup\\7.lw-old\\cutline.exe");
    REQUIRE(ensure_directory_exists(box.dir + L"\\.lw\\kept-0\\0.lw-old").is_ok());

    CHECK(box.uninstall().empty());
    CHECK_FALSE(exists(box.dir));
}

TEST_CASE("an update records nothing that no install recorded")
{
    const Sandbox box;
    REQUIRE(box.install("1", kOld).is_ok());
    put(box.dir + L"\\mine.txt");
    // Gone when the update runs, so whatever has the name afterwards is not ours.
    REQUIRE(DeleteFileW((box.dir + L"\\old.dll").c_str()));
    REQUIRE(box.install("2", kNew).is_ok());
    put(box.dir + L"\\old.dll", "mine");

    CHECK(box.times_recorded(L"mine.txt") == 0);
    CHECK(box.times_recorded(L"old.dll") == 0);

    const std::vector<std::string> warnings = box.uninstall();
    CHECK(exists(box.dir + L"\\mine.txt"));
    CHECK(get(box.dir + L"\\old.dll") == "mine");
    CHECK_FALSE(exists(box.dir + L"\\plugins"));
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find("mine.txt") != std::string::npos);
    CHECK(warnings[0].find("old.dll") != std::string::npos);
    CHECK(warnings[0].find(".lw") == std::string::npos);
}

TEST_CASE("another product in the same folder does not take over its files")
{
    const Sandbox box;
    REQUIRE(box.install("1", kOld).is_ok());
    REQUIRE(box.install("1", {"pairwise.exe"}, nullptr, L"Pairwise").is_ok());
    CHECK(box.times_recorded(L"old.dll") == 0);
}

TEST_CASE("many files left behind are not all named")
{
    const Sandbox box;
    REQUIRE(box.install("1", kNew).is_ok());
    for (int i = 0; i < 40; ++i)
    {
        put(box.dir + L"\\log\\" + std::to_wstring(i) + L".txt");
    }
    const std::vector<std::string> warnings = box.uninstall();
    REQUIRE(warnings.size() == 1);
    CHECK(std::count(warnings[0].begin(), warnings[0].end(), ',') < 15);
    CHECK(warnings[0].find("and more") != std::string::npos);
}

TEST_CASE("the last step removes a recorded file that was in use before")
{
    // The manifest is what run_uninstall leaves when it could not remove one.
    const Sandbox box;
    REQUIRE(box.install("1", kOld).is_ok());
    REQUIRE(finish_uninstall(box.dir).is_ok());
    CHECK_FALSE(exists(box.dir));
}

TEST_CASE("an install folder that is a link stays while there are files behind it")
{
    const Sandbox box;
    REQUIRE(ensure_directory_exists(box.outside).is_ok());
    make_junction(box.dir, box.outside);
    REQUIRE(box.install("1", kNew).is_ok());
    put(box.dir + L"\\mine.txt");

    CHECK(box.uninstall().size() == 1);
    CHECK(exists(box.dir + L"\\mine.txt"));
    CHECK_FALSE(exists(box.outside + L"\\cutline.exe"));
}

TEST_CASE("an install does not write through a directory link")
{
    const Sandbox box;
    put(box.outside + L"\\base.dat", "somebody else's");
    make_junction(box.dir + L"\\data", box.outside);

    const Status s = box.install("1", {"cutline.exe", "data\\base.dat"});

    CHECK_FALSE(s.is_ok());
    CHECK(s.message().find("Cutline\\data is a link") != std::string::npos);
    CHECK(get(box.outside + L"\\base.dat") == "somebody else's");
    CHECK_FALSE(exists(box.dir + L"\\cutline.exe"));
}

TEST_CASE("undoing an install does not reach through a directory link")
{
    const Sandbox box;
    put(box.outside + L"\\base.dat", "somebody else's");
    const std::wstring backup = Journal::backup_path_for(L"data\\base.dat", 0);
    put(box.dir + L"\\" + backup, "original");
    make_junction(box.dir + L"\\data", box.outside);

    Journal journal;
    REQUIRE(journal.begin(box.dir).is_ok());
    SUBCASE("a file it created")
    {
        REQUIRE(journal.record(JournalOp::FileCreated, L"data\\base.dat").is_ok());
        CHECK(journal.rollback().kept.empty());
    }
    SUBCASE("a file it replaced")
    {
        REQUIRE(journal.record(JournalOp::FileReplaced, L"data\\base.dat", backup).is_ok());
        const Undone undone = Journal::recover(box.dir);
        REQUIRE(undone.kept.size() == 1);
        CHECK(get(undone.kept[0]) == "original");
    }
    CHECK(get(box.outside + L"\\base.dat") == "somebody else's");
}

TEST_CASE("a saved original that cannot be put back is kept, and the message says where")
{
    const Sandbox box;
    crash_after_replacing(box);
    const std::wstring kept = box.dir + L"\\.lw\\kept-0\\0.lw-old\\cutline.exe";

    {
        const Held held(box.dir + L"\\cutline.exe");
        const Undone undone = Journal::recover(box.dir);
        CHECK_FALSE(undone.journal_kept);
        REQUIRE(undone.kept.size() == 1);
        CHECK(to_utf8(undone.kept[0]) == to_utf8(kept));
    }
    CHECK(get(kept) == "original");
    CHECK_FALSE(exists(box.dir + L"\\.lw\\install.journal"));

    // An install that succeeds clears its own originals and leaves this one.
    REQUIRE(box.install("2", kNew).is_ok());
    CHECK(get(kept) == "original");

    // So does an uninstall, which removes everything around it.
    const std::vector<std::string> warnings = box.uninstall();
    CHECK(get(kept) == "original");
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find(to_utf8(box.dir + L"\\.lw\\kept-0")) != std::string::npos);
    CHECK_FALSE(exists(box.dir + L"\\cutline.exe"));
    CHECK_FALSE(exists(box.dir + L"\\.lw\\uninstall.exe"));
    CHECK_FALSE(exists(box.dir + L"\\.lw\\install.manifest"));

    // Once it has been taken out, installing and removing leaves nothing again.
    REQUIRE(DeleteFileW(kept.c_str()));
    REQUIRE(box.install("3", kNew).is_ok());
    CHECK(box.uninstall().empty());
    CHECK_FALSE(exists(box.dir));
}

TEST_CASE("an install does not start over an original that can be neither restored nor moved")
{
    const Sandbox box;
    crash_after_replacing(box);
    const std::wstring backup = box.dir + L"\\" + Journal::backup_path_for(L"cutline.exe", 0);

    {
        const Held held(backup);
        const Status s = box.install("2", kNew);
        CHECK_FALSE(s.is_ok());
        CHECK(s.message().find(to_utf8(backup)) != std::string::npos);
        CHECK(get(backup) == "original");
        CHECK_FALSE(exists(box.dir + L"\\new.dll"));
    }

    // The journal is still there, so the next run puts it back.
    const Undone undone = Journal::recover(box.dir);
    CHECK(undone.kept.empty());
    CHECK(get(box.dir + L"\\cutline.exe") == "original");
}

TEST_CASE("a replacement that was recorded and never made leaves the original alone")
{
    const Sandbox box;
    put(box.dir + L"\\cutline.exe", "original");
    REQUIRE(ensure_directory_exists(box.dir + L"\\.lw").is_ok());
    Journal journal;
    REQUIRE(journal.begin(box.dir).is_ok());
    REQUIRE(journal
                .record(JournalOp::FileReplaced, L"cutline.exe",
                        Journal::backup_path_for(L"cutline.exe", 0))
                .is_ok());

    SUBCASE("the install fails") { CHECK(journal.rollback().kept.empty()); }
    SUBCASE("the install crashed") { CHECK(Journal::recover(box.dir).kept.empty()); }
    CHECK(get(box.dir + L"\\cutline.exe") == "original");
}
