#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <windows.h>

#include <shlobj.h>

#include <string>
#include <vector>

#include "folders.h"
#include "hooks.h"
#include "lwi/config.h"
#include "lwi/hash.h"
#include "lwi/win_file.h"
#include "ops.h"

using namespace lwi;
using namespace lwi::stub;

// What happens to a computer where 0.4.1 recorded "\Cutline" as the location,
// and the other ways a path could end up without a drive.
//
// Everything is written below the working directory, which under ctest is the
// build tree. Two folders there stand in for drives. The registry is only read.

namespace
{

/// Two stand-in drives, removed afterwards.
struct Drives
{
    std::wstring base;
    std::vector<std::wstring> roots;

    Drives()
    {
        wchar_t cwd[MAX_PATH]{};
        const DWORD n = GetCurrentDirectoryW(MAX_PATH, cwd);
        REQUIRE(n > 0);
        REQUIRE(n < MAX_PATH);
        base = std::wstring(cwd) + L"\\lwi-location-" + std::to_wstring(GetCurrentProcessId());
        roots = {base + L"\\c", base + L"\\d"};
        for (const std::wstring& root : roots)
        {
            REQUIRE(ensure_directory_exists(root).is_ok());
        }
    }
    ~Drives() { remove_directory_tree(base); }
    Drives(const Drives&) = delete;
    Drives& operator=(const Drives&) = delete;

    void install(size_t drive, const std::wstring& product, Scope scope = Scope::User) const
    {
        InstallRecord record;
        record.arp_key = product;
        record.product = product;
        record.scope = scope;
        REQUIRE(record.save(roots[drive] + L"\\Cutline").is_ok());
    }

    [[nodiscard]] bool has_manifest(size_t drive) const
    {
        return GetFileAttributesW((roots[drive] + L"\\Cutline\\.lw\\install.manifest").c_str()) !=
               INVALID_FILE_ATTRIBUTES;
    }
};

const std::wstring kProper = L"C:\\Users\\someone\\AppData\\Local\\Programs\\Cutline";

InstallPlan cutline()
{
    InstallPlan plan;
    plan.scope = Scope::User;
    plan.product = L"Cutline";
    plan.install_dir = kProper;
    return plan;
}

HRESULT STDAPICALLTYPE always_fails(REFKNOWNFOLDERID, DWORD, HANDLE, PWSTR* path)
{
    *path = nullptr;
    return E_FAIL;
}

struct LookupScope
{
    FolderLookup previous;
    explicit LookupScope(FolderLookup lookup) : previous(set_folder_lookup(lookup)) {}
    ~LookupScope() { set_folder_lookup(previous); }
    LookupScope(const LookupScope&) = delete;
    LookupScope& operator=(const LookupScope&) = delete;
};

/// A hook on a binary every Windows has, so it can really be started.
Config whoami_hook(const std::wstring& dir, const std::string& argument)
{
    Sha256 digest{};
    REQUIRE(sha256_file(dir + L"\\whoami.exe", digest).is_ok());
    Config config;
    config.set("hooks.post_install.0.id", "probe");
    config.set("hooks.post_install.0.run", "payload:whoami.exe");
    config.set("hooks.post_install.0.sha256", to_hex(digest));
    config.set("hooks.post_install.0.vital", "true");
    config.set("hooks.post_install.0.args.0", argument);
    return config;
}

} // namespace

TEST_CASE("an update follows a location without a drive to the folder that holds the product")
{
    const Drives drives;
    drives.install(0, L"Cutline");

    InstallPlan plan = cutline();
    CHECK(settle_install_dir(L"\\Cutline", drives.roots, false, plan).empty());
    CHECK(to_utf8(plan.install_dir) == to_utf8(drives.roots[0] + L"\\Cutline"));
    CHECK(is_full_path(plan.install_dir));
}

TEST_CASE("a folder of the same name that is not this install is left alone, with a message")
{
    const Drives drives;
    SUBCASE("there is no such folder") {}
    SUBCASE("it has no manifest")
    {
        REQUIRE(ensure_directory_exists(drives.roots[0] + L"\\Cutline").is_ok());
    }
    SUBCASE("it is another product") { drives.install(0, L"Pairwise"); }
    SUBCASE("it is a machine install") { drives.install(0, L"Cutline", Scope::Machine); }

    InstallPlan plan = cutline();
    const std::string note = settle_install_dir(L"\\Cutline", drives.roots, false, plan);
    CHECK(note.find("\"\\Cutline\"") != std::string::npos);
    CHECK(to_utf8(plan.install_dir) == to_utf8(kProper));
}

TEST_CASE("two candidate folders are both left alone, and both named")
{
    const Drives drives;
    drives.install(0, L"Cutline");
    drives.install(1, L"Cutline");

    InstallPlan plan = cutline();
    const std::string note = settle_install_dir(L"\\Cutline", drives.roots, false, plan);
    CHECK(note.find(to_utf8(drives.roots[0] + L"\\Cutline")) != std::string::npos);
    CHECK(note.find(to_utf8(drives.roots[1] + L"\\Cutline")) != std::string::npos);
    CHECK(to_utf8(plan.install_dir) == to_utf8(kProper));
    CHECK(drives.has_manifest(0));
    CHECK(drives.has_manifest(1));
}

TEST_CASE("a directory from the command line wins, and the old copy is named")
{
    const Drives drives;
    drives.install(0, L"Cutline");

    InstallPlan plan = cutline();
    const std::string note = settle_install_dir(L"\\Cutline", drives.roots, true, plan);
    CHECK(note.find(to_utf8(drives.roots[0] + L"\\Cutline")) != std::string::npos);
    CHECK(to_utf8(plan.install_dir) == to_utf8(kProper));

    plan.install_dir = drives.roots[0] + L"\\Cutline";
    CHECK(settle_install_dir(L"\\Cutline", drives.roots, true, plan).empty());
}

TEST_CASE("a recorded location that is empty or complete changes nothing")
{
    const Drives drives;
    drives.install(0, L"Cutline");

    for (const wchar_t* recorded : {L"", L"C:\\Elsewhere\\Cutline"})
    {
        InstallPlan plan = cutline();
        CHECK(settle_install_dir(recorded, drives.roots, false, plan).empty());
        CHECK(to_utf8(plan.install_dir) == to_utf8(kProper));
    }
}

TEST_CASE("an uninstall refuses a folder without a drive and removes nothing")
{
    const Drives drives;
    drives.install(0, L"Cutline");

    // The same folder with the drive cut off. The working directory is on that
    // drive, so this resolves, which is exactly why it has to be refused.
    const std::wstring full = drives.roots[0] + L"\\Cutline";
    REQUIRE(full[1] == L':');
    const Status s = run_uninstall(full.substr(2));
    CHECK_FALSE(s.is_ok());
    CHECK(s.message().find("not a full path") != std::string::npos);
    CHECK(drives.has_manifest(0));
}

TEST_CASE("only a path with a drive or a share is a full path")
{
    for (const wchar_t* good : {L"C:\\Cutline", L"c:/Apps/Cutline", L"\\\\server\\share\\Cutline",
                                L"\\\\?\\C:\\Cutline", L"\\\\?\\UNC\\server\\share\\Cutline"})
    {
        CAPTURE(to_utf8(good));
        CHECK(is_full_path(good));
    }
    for (const wchar_t* bad : {L"", L"\\", L"\\Cutline", L"/Cutline", L"Cutline", L"..\\Cutline",
                               L"C:", L"C:Cutline", L"\\\\", L"\\\\server", L"\\\\server\\",
                               L"\\\\.\\C:\\Cutline", L"\\\\?\\Cutline"})
    {
        CAPTURE(to_utf8(bad));
        CHECK_FALSE(is_full_path(bad));
    }
}

TEST_CASE("an install directory without a drive is refused wherever it came from")
{
    std::wstring dir;
    CHECK_FALSE(choose_install_dir(L"\\Cutline", L"C:\\Cutline", L"Cutline", dir).is_ok());
    CHECK(dir.empty());
    CHECK_FALSE(choose_install_dir(L"", L"\\Cutline", L"Cutline", dir).is_ok());
    CHECK_FALSE(choose_install_dir(L"", L"{NoSuchToken}\\Cutline", L"Cutline", dir).is_ok());

    CHECK(choose_install_dir(L"D:\\Mine", L"C:\\Cutline", L"Cutline", dir).is_ok());
    CHECK(to_utf8(dir) == "D:\\Mine");
    CHECK(choose_install_dir(L"", L"", L"Cutline", dir).is_ok());
    CHECK(to_utf8(dir) == to_utf8(known_folder(FOLDERID_ProgramFilesX64) + L"\\Cutline"));

    const LookupScope scope(&always_fails);
    CHECK_FALSE(choose_install_dir(L"", L"", L"Cutline", dir).is_ok());
}

TEST_CASE("a hook does not run with a folder that could not be resolved")
{
    InstallPlan plan = cutline();
    plan.product = L"lwi-test-no-such-product";
    plan.install_dir = known_folder(FOLDERID_System);
    REQUIRE(!plan.install_dir.empty());
    const LookupScope scope(&always_fails);

    std::vector<HookOutcome> outcomes;
    CHECK_FALSE(run_hooks(Phase::PostInstall,
                          whoami_hook(plan.install_dir, "{UserDesktop}\\note.txt"), plan,
                          outcomes));
    REQUIRE(outcomes.size() == 1);
    CHECK_FALSE(outcomes[0].ran);
    CHECK(outcomes[0].detail.find("{UserDesktop}") != std::string::npos);

    // Empty on a fresh install by design, and a folder the hook does not ask for
    // is no reason to stop it.
    outcomes.clear();
    run_hooks(Phase::PostInstall, whoami_hook(plan.install_dir, "{PriorVersion}"), plan, outcomes);
    REQUIRE(outcomes.size() == 1);
    CHECK(outcomes[0].ran);
}
