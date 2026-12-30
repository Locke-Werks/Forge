#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <windows.h>

#include <string>
#include <utility>
#include <vector>

#include "lwi/container.h"
#include "lwi/pe_layout.h"
#include "lwi/win_file.h"
#include "ops.h"

using namespace lwi;
using namespace lwi::stub;

// What an uninstall leaves in the registry after an update: the state from
// before the first install, and nothing that a version of the product wrote.
//
// The installs are real ones. HKEY_CURRENT_USER is pointed at a hive file below
// the working directory, which under ctest is the build tree, so no key of the
// account running this is read or written.

namespace
{

const std::wstring kRun = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const std::wstring kVendor = L"Software\\Cutline Test";
const std::wstring kEnvironment = L"Environment";
const std::wstring kClasses = L"Software\\Classes";

using Settings = std::vector<std::pair<std::string, std::string>>;

struct Sandbox
{
    std::wstring base;
    std::wstring dir;
    HKEY hive = nullptr;

    Sandbox()
    {
        wchar_t cwd[MAX_PATH]{};
        const DWORD n = GetCurrentDirectoryW(MAX_PATH, cwd);
        REQUIRE(n > 0);
        REQUIRE(n < MAX_PATH);
        base = std::wstring(cwd) + L"\\lwi-actions-" + std::to_wstring(GetCurrentProcessId());
        dir = base + L"\\Cutline";
        REQUIRE(ensure_directory_exists(base).is_ok());
        REQUIRE(RegLoadAppKeyW((base + L"\\user.hive").c_str(), &hive, KEY_ALL_ACCESS, 0, 0) ==
                ERROR_SUCCESS);
        REQUIRE(RegOverridePredefKey(HKEY_CURRENT_USER, hive) == ERROR_SUCCESS);

        // Every account has these, with something in them.
        write(kRun, L"Other", L"other.exe");
        write(kEnvironment, L"TEMP", L"C:\\Temp");
        write(kClasses + L"\\.txt", L"", L"txtfile");
    }
    ~Sandbox()
    {
        RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        RegCloseKey(hive);
        remove_directory_tree(base);
    }
    Sandbox(const Sandbox&) = delete;
    Sandbox& operator=(const Sandbox&) = delete;

    void write(const std::wstring& key, const std::wstring& name, const std::wstring& value) const
    {
        REQUIRE(RegSetKeyValueW(hive, key.c_str(), name.c_str(), REG_SZ, value.c_str(),
                                static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) ==
                ERROR_SUCCESS);
    }

    [[nodiscard]] std::string read(const std::wstring& key, const std::wstring& name) const
    {
        wchar_t buffer[1024]{};
        DWORD size = sizeof(buffer);
        const LSTATUS rc =
            RegGetValueW(hive, key.c_str(), name.c_str(),
                         RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, nullptr, buffer,
                         &size);
        return rc == ERROR_SUCCESS ? to_utf8(buffer) : "(missing)";
    }

    [[nodiscard]] bool has_key(const std::wstring& key) const
    {
        HKEY handle = nullptr;
        if (RegOpenKeyExW(hive, key.c_str(), 0, KEY_READ, &handle) != ERROR_SUCCESS)
        {
            return false;
        }
        RegCloseKey(handle);
        return true;
    }

    void install(const std::string& version, const Settings& settings) const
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
        config.set("product.name", "Cutline");
        config.set("product.version", version);
        config.set("install.scope", "user");
        for (const auto& [key, value] : settings)
        {
            config.set(key, value);
        }
        std::vector<uint8_t> blob;
        REQUIRE(config.encode(blob).is_ok());

        ContainerWriter writer;
        writer.set_config(blob);
        REQUIRE(writer.add_file("cutline.exe", std::vector<uint8_t>(version.begin(), version.end()))
                    .is_ok());
        std::vector<uint8_t> container;
        REQUIRE(writer.build(layout.payload_end, container).is_ok());
        image.insert(image.end(), container.begin(), container.end());

        ContainerReader reader;
        REQUIRE(reader.open(image).is_ok());
        std::vector<std::string> warnings;
        REQUIRE(run_install(reader, config, plan_from_config(config, dir), nullptr, &warnings)
                    .is_ok());
        REQUIRE(warnings.empty());
    }

    void uninstall() const
    {
        std::vector<std::string> warnings;
        bool failed = false;
        REQUIRE(run_uninstall(dir, &warnings, &failed).is_ok());
        REQUIRE_FALSE(failed);
        REQUIRE(finish_uninstall(dir).is_ok());
    }
};

Settings registry_write(const std::wstring& key, const std::string& name, const std::string& value)
{
    return {{"actions.0.type", "registry_write"},
            {"actions.0.hive", "HKCU"},
            {"actions.0.key", to_utf8(key)},
            {"actions.0.name", name},
            {"actions.0.value", value}};
}

Settings env(const std::string& name, const std::string& value)
{
    return {{"actions.0.type", "env"}, {"actions.0.name", name}, {"actions.0.value", value}};
}

const Settings kPathAppend = {{"actions.0.type", "path_append"},
                              {"actions.0.value", "{InstallDir}"}};

const Settings kAssociation = {{"assoc.0.progid", "Cutline.Test"},
                               {"assoc.0.extension", ".cutlinetest"},
                               {"assoc.0.open_command", "{InstallDir}\\cutline.exe"}};

} // namespace

TEST_CASE("an uninstall after an update removes the product's autostart entry")
{
    const Sandbox box;
    box.install("1", registry_write(kRun, "Cutline", "{InstallDir}\\cutline.exe --v{Version}"));
    REQUIRE(box.read(kRun, L"Cutline") == to_utf8(box.dir) + "\\cutline.exe --v1");
    box.install("2", registry_write(kRun, "Cutline", "{InstallDir}\\cutline.exe --v{Version}"));
    REQUIRE(box.read(kRun, L"Cutline") == to_utf8(box.dir) + "\\cutline.exe --v2");

    box.uninstall();
    CHECK(box.read(kRun, L"Cutline") == "(missing)");
    CHECK(box.read(kRun, L"Other") == "other.exe");
}

TEST_CASE("an uninstall after two updates restores the value from before the first install")
{
    const Sandbox box;
    box.write(kVendor, L"Handler", L"the user's own");
    box.install("1", registry_write(kVendor, "Handler", "cutline {Version}"));
    box.install("2", registry_write(kVendor, "Handler", "cutline {Version}"));
    box.install("3", registry_write(kVendor, "Handler", "cutline {Version}"));
    REQUIRE(box.read(kVendor, L"Handler") == "cutline 3");

    box.uninstall();
    CHECK(box.read(kVendor, L"Handler") == "the user's own");
}

TEST_CASE("an uninstall after an update removes the keys the first install created")
{
    const Sandbox box;
    box.install("1", registry_write(kVendor + L"\\Settings", "Version", "{Version}"));
    box.install("2", registry_write(kVendor + L"\\Settings", "Version", "{Version}"));

    box.uninstall();
    CHECK(box.read(kVendor + L"\\Settings", L"Version") == "(missing)");
    CHECK_FALSE(box.has_key(kVendor));
}

TEST_CASE("an uninstall after an update removes the product's environment variable")
{
    const Sandbox box;
    box.install("1", env("CUTLINE_TEST_HOME", "{InstallDir}\\{Version}"));
    box.install("2", env("CUTLINE_TEST_HOME", "{InstallDir}\\{Version}"));
    REQUIRE(box.read(kEnvironment, L"CUTLINE_TEST_HOME") == to_utf8(box.dir) + "\\2");

    box.uninstall();
    CHECK(box.read(kEnvironment, L"CUTLINE_TEST_HOME") == "(missing)");
    CHECK(box.read(kEnvironment, L"TEMP") == "C:\\Temp");
}

TEST_CASE("an uninstall after an update removes the product's PATH entry")
{
    const Sandbox box;
    box.write(kEnvironment, L"Path", L"C:\\Tools");
    box.install("1", kPathAppend);
    box.install("2", kPathAppend);
    REQUIRE(box.read(kEnvironment, L"Path") == "C:\\Tools;" + to_utf8(box.dir));

    box.uninstall();
    CHECK(box.read(kEnvironment, L"Path") == "C:\\Tools");
}

TEST_CASE("an uninstall after an update removes the product's file association")
{
    const Sandbox box;
    box.install("1", kAssociation);
    box.install("2", kAssociation);
    REQUIRE(box.has_key(kClasses + L"\\Cutline.Test"));
    REQUIRE(box.has_key(kClasses + L"\\.cutlinetest"));

    box.uninstall();
    CHECK_FALSE(box.has_key(kClasses + L"\\Cutline.Test"));
    CHECK_FALSE(box.has_key(kClasses + L"\\.cutlinetest"));
    CHECK(box.has_key(kClasses + L"\\.txt"));
}

TEST_CASE("an uninstall undoes what only the version before the update did")
{
    const Sandbox box;
    SUBCASE("a registry value")
    {
        box.install("1", registry_write(kRun, "Cutline", "{InstallDir}\\cutline.exe"));
        box.install("2", {});
        box.uninstall();
        CHECK(box.read(kRun, L"Cutline") == "(missing)");
    }
    SUBCASE("a PATH entry")
    {
        box.write(kEnvironment, L"Path", L"C:\\Tools");
        box.install("1", kPathAppend);
        box.install("2", {});
        box.uninstall();
        CHECK(box.read(kEnvironment, L"Path") == "C:\\Tools");
    }
    SUBCASE("a file association")
    {
        box.install("1", kAssociation);
        box.install("2", {});
        box.uninstall();
        CHECK_FALSE(box.has_key(kClasses + L"\\Cutline.Test"));
        CHECK_FALSE(box.has_key(kClasses + L"\\.cutlinetest"));
    }
}

TEST_CASE("an uninstall without an update restores what was there")
{
    // Holds before the fix too: the fault is in the update, not in the undo.
    const Sandbox box;
    box.write(kVendor, L"Handler", L"the user's own");
    box.install("1", registry_write(kVendor, "Handler", "cutline"));
    box.uninstall();
    CHECK(box.read(kVendor, L"Handler") == "the user's own");
}
