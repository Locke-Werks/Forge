#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <windows.h>

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <cwchar>
#include <string>

#include "checks.h"
#include "folders.h"
#include "lwi/config.h"
#include "lwi/win_file.h"
#include "ops.h"

using namespace lwi;
using namespace lwi::stub;

// A new Windows account has no %LOCALAPPDATA%\Programs until something creates
// it. SHGetKnownFolderPath fails for a folder that is not there unless it is
// told not to verify, and the installer turned that failure into an empty
// string: "{LocalPrograms}\Cutline" became "\Cutline", the root of the drive.
//
// Nothing here creates, renames or deletes a folder.

namespace
{

/// Under the real temp directory so the drive exists, below a name that does not.
std::wstring missing_programs()
{
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetTempPathW(MAX_PATH, buf);
    return std::wstring(buf, n) + L"lwi-test-no-such-profile\\AppData\\Local\\Programs";
}

HRESULT give(const std::wstring& value, PWSTR* path)
{
    const size_t bytes = (value.size() + 1) * sizeof(wchar_t);
    *path = static_cast<PWSTR>(CoTaskMemAlloc(bytes));
    if (*path == nullptr)
    {
        return E_OUTOFMEMORY;
    }
    wmemcpy(*path, value.c_str(), value.size() + 1);
    return S_OK;
}

/// Answers for the Programs folder the way Windows does on a new account.
HRESULT STDAPICALLTYPE new_account(REFKNOWNFOLDERID id, DWORD flags, HANDLE token, PWSTR* path)
{
    if (!IsEqualGUID(id, FOLDERID_UserProgramFiles))
    {
        return SHGetKnownFolderPath(id, flags, token, path);
    }
    *path = nullptr;
    if ((flags & (KF_FLAG_DONT_VERIFY | KF_FLAG_CREATE)) == 0)
    {
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }
    return give(missing_programs(), path);
}

/// A lookup no flag can rescue.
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

} // namespace

TEST_CASE("{LocalPrograms} resolves on an account that has no Programs folder yet")
{
    const LookupScope scope(&new_account);

    std::wstring dir;
    const Status s = expand_install_dir(L"{LocalPrograms}\\Cutline", dir);
    CHECK(s.is_ok());
    CHECK(to_utf8(dir) == to_utf8(missing_programs() + L"\\Cutline"));
}

TEST_CASE("the disk space check passes when the Programs folder does not exist yet")
{
    const LookupScope scope(&new_account);

    std::wstring dir;
    const Status s = expand_install_dir(L"{LocalPrograms}\\Afterlight", dir);
    CHECK(s.is_ok());

    Config config;
    config.set("product.name", "lwi-test-no-such-product");
    config.set("install.scope", "user");
    config.set("preflight.0.type", "free_disk_space");
    config.set("preflight.0.bytes", "1");

    const auto outcomes = run_preflight(config, plan_from_config(config, dir));
    REQUIRE(!outcomes.empty());
    CHECK(outcomes[0].type == "free_disk_space");
    INFO(to_utf8(outcomes[0].detail));
    CHECK(outcomes[0].state == CheckState::Pass);
}

TEST_CASE("a token that cannot be resolved is an error, never an empty string")
{
    const LookupScope scope(&always_fails);

    std::wstring dir;
    const Status s = expand_install_dir(L"{LocalPrograms}\\Cutline", dir);
    CHECK_FALSE(s.is_ok());
    CHECK(s.message().find("{LocalPrograms}") != std::string::npos);
    CHECK(to_utf8(dir) != "\\Cutline");
}

// The two cases above rest on a stand-in. This one asks the real shell, using
// whichever registered folders happen to be missing on this machine.
TEST_CASE("folders missing on this machine resolve through the real lookup")
{
    REQUIRE(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)));

    IKnownFolderManager* manager = nullptr;
    REQUIRE(SUCCEEDED(CoCreateInstance(CLSID_KnownFolderManager, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&manager))));
    KNOWNFOLDERID* ids = nullptr;
    UINT count = 0;
    REQUIRE(SUCCEEDED(manager->GetFolderIds(&ids, &count)));

    int missing = 0;
    for (UINT i = 0; i < count; ++i)
    {
        PWSTR path = nullptr;
        const HRESULT verified = SHGetKnownFolderPath(ids[i], KF_FLAG_DEFAULT, nullptr, &path);
        CoTaskMemFree(path);
        if (verified != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) &&
            verified != HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND))
        {
            continue;
        }

        path = nullptr;
        const HRESULT unverified =
            SHGetKnownFolderPath(ids[i], KF_FLAG_DONT_VERIFY, nullptr, &path);
        const std::wstring expected =
            SUCCEEDED(unverified) && path != nullptr ? std::wstring(path) : std::wstring();
        CoTaskMemFree(path);
        if (expected.empty())
        {
            continue;
        }

        ++missing;
        CHECK(to_utf8(known_folder(ids[i])) == to_utf8(expected));
    }
    MESSAGE("registered folders missing on this machine: ", missing);

    CoTaskMemFree(ids);
    manager->Release();
    CoUninitialize();
}
