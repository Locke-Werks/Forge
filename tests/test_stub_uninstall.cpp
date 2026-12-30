#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <windows.h>

#include <winioctl.h>

#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

#include "journal.h"
#include "lwi/win_file.h"
#include "ops.h"

using namespace lwi;
using namespace lwi::stub;

// What an uninstall may delete: the files the install recorded and Forge's own
// .lw folder. Everything else in the install directory belongs to somebody else,
// and so does whatever a directory link points to.
//
// Everything is written below the working directory, which under ctest is the
// build tree, the targets of the links included. No registry key is touched: the
// records here name none.

namespace
{

bool exists(const std::wstring& path)
{
    return GetFileAttributesW(long_path(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

void put(const std::wstring& path)
{
    REQUIRE(ensure_directory_exists(path.substr(0, path.find_last_of(L'\\'))).is_ok());
    REQUIRE(write_whole_file(path, std::vector<uint8_t>{'x'}).is_ok());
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
    const size_t print_bytes = target.size() * sizeof(wchar_t);
    const size_t names_bytes = substitute_bytes + print_bytes + 2 * sizeof(wchar_t);

    Header header{};
    header.tag = IO_REPARSE_TAG_MOUNT_POINT;
    header.data_length =
        static_cast<WORD>(sizeof(Header) - offsetof(Header, substitute_offset) + names_bytes);
    header.substitute_length = static_cast<WORD>(substitute_bytes);
    header.print_offset = static_cast<WORD>(substitute_bytes + sizeof(wchar_t));
    header.print_length = static_cast<WORD>(print_bytes);

    std::vector<uint8_t> buffer(sizeof(Header) + names_bytes, 0);
    std::memcpy(buffer.data(), &header, sizeof(header));
    std::memcpy(buffer.data() + sizeof(Header), substitute.data(), substitute_bytes);
    std::memcpy(buffer.data() + sizeof(Header) + header.print_offset, target.data(), print_bytes);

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

/// An installed product, and next to it a folder that has nothing to do with it.
struct Installed
{
    std::wstring base;
    std::wstring dir;
    std::wstring outside;

    Installed()
    {
        wchar_t cwd[MAX_PATH]{};
        const DWORD n = GetCurrentDirectoryW(MAX_PATH, cwd);
        REQUIRE(n > 0);
        REQUIRE(n < MAX_PATH);
        base = std::wstring(cwd) + L"\\lwi-uninstall-" + std::to_wstring(GetCurrentProcessId());
        dir = base + L"\\Cutline";
        outside = base + L"\\outside";
        put(outside + L"\\photo.jpg");
        put(outside + L"\\sub\\letter.txt");

        put(dir + L"\\cutline.exe");
        put(dir + L"\\data\\base.dat");
        // Not in the record, so run_uninstall leaves it, as it has to leave the
        // image it is running from in a real uninstall.
        put(dir + L"\\.lw\\uninstall.exe");

        InstallRecord record;
        record.scope = Scope::User;
        record.product = L"Cutline";
        record.files = {L"cutline.exe", L"data\\base.dat"};
        record.directories = {L"data", L".lw"};
        REQUIRE(record.save(dir).is_ok());
    }
    ~Installed() { remove_directory_tree(base); }
    Installed(const Installed&) = delete;
    Installed& operator=(const Installed&) = delete;

    /// Both steps, in the order the uninstaller and its copy in temp run them.
    [[nodiscard]] std::string uninstall() const
    {
        std::vector<std::string> warnings;
        REQUIRE(run_uninstall(dir, &warnings).is_ok());
        REQUIRE(finish_uninstall(dir).is_ok());
        std::string text;
        for (const std::string& warning : warnings)
        {
            text += warning + "\n";
        }
        return text;
    }

    void check_outside_untouched() const
    {
        CHECK(exists(outside + L"\\photo.jpg"));
        CHECK(exists(outside + L"\\sub\\letter.txt"));
    }

    void check_product_gone() const
    {
        CHECK_FALSE(exists(dir + L"\\cutline.exe"));
        CHECK_FALSE(exists(dir + L"\\.lw"));
    }
};

} // namespace

TEST_CASE("an uninstall of an untouched install leaves nothing and says nothing")
{
    const Installed product;
    CHECK(product.uninstall().empty());
    CHECK_FALSE(exists(product.dir));
    product.check_outside_untouched();
}

TEST_CASE("an uninstall keeps files the install did not put there, and names them")
{
    const Installed product;
    put(product.dir + L"\\notes.txt");
    put(product.dir + L"\\data\\mine.dat");
    put(product.dir + L"\\projects\\2026\\cut.prj");

    const std::string warnings = product.uninstall();

    CHECK(exists(product.dir + L"\\notes.txt"));
    CHECK(exists(product.dir + L"\\data\\mine.dat"));
    CHECK(exists(product.dir + L"\\projects\\2026\\cut.prj"));
    CHECK_FALSE(exists(product.dir + L"\\data\\base.dat"));
    product.check_product_gone();

    // The folder that stays is the least a warning has to name.
    CAPTURE(warnings);
    CHECK(warnings.find(to_utf8(product.dir)) != std::string::npos);
}

TEST_CASE("an uninstall does not follow a directory link in the install directory")
{
    const Installed product;
    make_junction(product.dir + L"\\link", product.outside);
    REQUIRE(exists(product.dir + L"\\link\\photo.jpg"));

    (void)product.uninstall();

    product.check_outside_untouched();
    product.check_product_gone();
}

TEST_CASE("an uninstall does not reach recorded files through a directory link")
{
    // A recorded folder that has since been replaced by a link to another one,
    // which holds a file of the same name.
    const Installed product;
    REQUIRE(DeleteFileW((product.dir + L"\\data\\base.dat").c_str()));
    REQUIRE(RemoveDirectoryW((product.dir + L"\\data").c_str()));
    put(product.outside + L"\\base.dat");
    make_junction(product.dir + L"\\data", product.outside);

    (void)product.uninstall();

    CHECK(exists(product.outside + L"\\base.dat"));
    product.check_outside_untouched();
    product.check_product_gone();
}

TEST_CASE("removing a directory tree removes a link, not what it points to")
{
    const Installed product;
    const std::wstring tree = product.base + L"\\tree";
    SUBCASE("the link is inside the tree")
    {
        put(tree + L"\\file.txt");
        make_junction(tree + L"\\link", product.outside);
    }
    SUBCASE("the link is the tree") { make_junction(tree, product.outside); }

    remove_directory_tree(tree);

    CHECK_FALSE(exists(tree));
    product.check_outside_untouched();
}

TEST_CASE("clearing the saved originals does not follow a directory link")
{
    const Installed product;
    Journal journal;
    REQUIRE(journal.begin(product.dir).is_ok());
    make_junction(product.dir + L"\\.lw\\backup\\link", product.outside);

    SUBCASE("after an install that succeeded") { REQUIRE(journal.commit().is_ok()); }
    SUBCASE("after an install that crashed") { Journal::recover(product.dir); }

    CHECK_FALSE(exists(product.dir + L"\\.lw\\backup"));
    product.check_outside_untouched();
}
