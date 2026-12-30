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
#include "undo.h"

using namespace lwi;
using namespace lwi::stub;

// How an update takes over the undo state of the version before it, where that
// is not simply the same actions again: records of older versions, changes made
// by others in between, updates that fail, and services.
//
// HKEY_CURRENT_USER is pointed at a hive file below the working directory, as in
// test_stub_actions.cpp. No service is created, opened or deleted.

namespace
{

const std::wstring kVendor = L"Software\\Cutline Test";
const std::wstring kEnvironment = L"Environment";
const std::wstring kClasses = L"Software\\Classes";
const std::wstring kArp =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Cutline";

using Settings = std::vector<std::pair<std::string, std::string>>;

Config entry(const Settings& fields)
{
    Config out;
    for (const auto& [key, value] : fields)
    {
        out.set(key, value);
    }
    return out;
}

Config service(const std::string& name)
{
    return entry({{"kind", "service"}, {"name", name}});
}

Config value(const std::string& key, const std::string& name, const std::string& prior)
{
    return entry({{"kind", "registry"},
                  {"hive", "HKCU"},
                  {"key", key},
                  {"name", name},
                  {"existed", "true"},
                  {"prior", prior}});
}

std::vector<Config> merge(const std::vector<Config>& previous, const std::vector<Config>& current)
{
    return undo_entries(carry_over_undo(undo_from_entries(previous), undo_from_entries(current)));
}

struct Sandbox
{
    std::wstring base;
    std::wstring dir;
    std::wstring manifest;
    HKEY hive = nullptr;

    Sandbox()
    {
        wchar_t cwd[MAX_PATH]{};
        const DWORD n = GetCurrentDirectoryW(MAX_PATH, cwd);
        REQUIRE(n > 0);
        REQUIRE(n < MAX_PATH);
        base = std::wstring(cwd) + L"\\lwi-undo-" + std::to_wstring(GetCurrentProcessId());
        dir = base + L"\\Cutline";
        manifest = dir + L"\\.lw\\install.manifest";
        REQUIRE(ensure_directory_exists(base).is_ok());
        REQUIRE(RegLoadAppKeyW((base + L"\\user.hive").c_str(), &hive, KEY_ALL_ACCESS, 0, 0) ==
                ERROR_SUCCESS);
        REQUIRE(RegOverridePredefKey(HKEY_CURRENT_USER, hive) == ERROR_SUCCESS);
        write(kEnvironment, L"TEMP", L"C:\\Temp");
    }
    ~Sandbox()
    {
        RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        RegCloseKey(hive);
        remove_directory_tree(base);
    }
    Sandbox(const Sandbox&) = delete;
    Sandbox& operator=(const Sandbox&) = delete;

    void write(const std::wstring& key, const std::wstring& name, const std::wstring& text) const
    {
        REQUIRE(RegSetKeyValueW(hive, key.c_str(), name.c_str(), REG_SZ, text.c_str(),
                                static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t))) ==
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

    [[nodiscard]] bool has_value(const std::wstring& key, const std::wstring& name) const
    {
        return RegGetValueW(hive, key.c_str(), name.c_str(), RRF_RT_ANY, nullptr, nullptr,
                            nullptr) == ERROR_SUCCESS;
    }

    [[nodiscard]] Status try_install(const std::string& version, const Settings& settings) const
    {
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
        for (const auto& [key, text] : settings)
        {
            config.set(key, text);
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
        return run_install(reader, config, plan_from_config(config, dir), nullptr, &warnings);
    }

    void install(const std::string& version, const Settings& settings) const
    {
        const Status s = try_install(version, settings);
        INFO(s.message());
        REQUIRE(s.is_ok());
    }

    void uninstall() const
    {
        std::vector<std::string> warnings;
        bool failed = false;
        REQUIRE(run_uninstall(dir, &warnings, &failed).is_ok());
        REQUIRE_FALSE(failed);
        REQUIRE(finish_uninstall(dir).is_ok());
    }

    [[nodiscard]] std::vector<uint8_t> manifest_bytes() const
    {
        std::vector<uint8_t> bytes;
        read_whole_file(manifest, bytes);
        return bytes;
    }

    /// Turns the record into what v0.4.1 would have written for the same config.
    void make_record_old() const
    {
        InstallRecord record;
        REQUIRE(record.load(dir).is_ok());
        std::vector<Config> old;
        for (const Config& now : undo_entries(record.undo))
        {
            Config stripped;
            for (const auto& [key, text] : now.entries())
            {
                if (key != "entry")
                {
                    stripped.set(key, text);
                }
            }
            old.push_back(stripped);
        }
        record.undo = undo_from_entries(old);
        REQUIRE(record.save(dir).is_ok());
    }
};

Settings handler(const std::string& text)
{
    return {{"actions.0.type", "registry_write"},
            {"actions.0.hive", "HKCU"},
            {"actions.0.key", to_utf8(kVendor)},
            {"actions.0.name", "Handler"},
            {"actions.0.value", text}};
}

Settings path_append(const std::string& text)
{
    return {{"actions.0.type", "path_append"}, {"actions.0.value", text}};
}

const Settings kAssociation = {{"assoc.0.progid", "Cutline.Test"},
                               {"assoc.0.extension", ".cutlinetest"},
                               {"assoc.0.open_command", "{InstallDir}\\cutline.exe --v{Version}"}};

/// Fails after everything has been applied and recorded, without running
/// anything: the payload has no such member.
Settings failing(Settings settings)
{
    settings.push_back({"hooks.post_install.0.id", "broken"});
    settings.push_back({"hooks.post_install.0.run", "payload:missing.exe"});
    settings.push_back({"hooks.post_install.0.vital", "true"});
    return settings;
}

} // namespace

TEST_CASE("a service the product created stays recorded through an update")
{
    SUBCASE("the update found it there and recorded nothing")
    {
        const auto merged = merge({service("CutlineSvc")}, {});
        REQUIRE(merged.size() == 1);
        CHECK(merged[0].get("kind") == "service");
        CHECK(merged[0].get("name") == "CutlineSvc");
    }
    SUBCASE("the update had to create it again")
    {
        CHECK(merge({service("CutlineSvc")}, {service("cutlinesvc")}).size() == 1);
    }
    SUBCASE("the update has another one")
    {
        CHECK(merge({service("CutlineSvc")}, {service("CutlineSync")}).size() == 2);
    }
    SUBCASE("one that no version created is not recorded")
    {
        CHECK(merge({}, {}).empty());
    }
}

TEST_CASE("a service reaches the record that an update writes")
{
    // Never uninstalled here, because that would ask the real service manager.
    const Sandbox box;
    box.install("1", {});
    InstallRecord record;
    REQUIRE(record.load(box.dir).is_ok());
    record.undo = undo_from_entries({service("CutlineTestNoSuchService")});
    REQUIRE(record.save(box.dir).is_ok());

    box.install("2", {});
    InstallRecord updated;
    REQUIRE(updated.load(box.dir).is_ok());
    const auto entries = undo_entries(updated.undo);
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].get("name") == "CutlineTestNoSuchService");
}

TEST_CASE("undo entries are matched by what they touch")
{
    const Config first = value("Software\\Cutline", "Handler", "original");

    SUBCASE("in another place in the list and in another case")
    {
        const auto merged = merge({first}, {value("Software\\Cutline", "New", "x"),
                                            value("SOFTWARE\\CUTLINE", "handler", "ours")});
        REQUIRE(merged.size() == 2);
        CHECK(merged[0].get("prior") == "original");
        CHECK(merged[1].get("name") == "New");
    }
    SUBCASE("another hive is another value")
    {
        Config machine = value("Software\\Cutline", "Handler", "x");
        machine.set("hive", "HKLM");
        CHECK(merge({first}, {machine}).size() == 2);
    }
    SUBCASE("an association that became actions")
    {
        const Config tree = entry(
            {{"kind", "regtree"}, {"hive", "HKCU"}, {"key", "SOFTWARE\\Classes\\Cutline"}});
        const auto merged =
            merge({tree}, {value("Software\\Classes\\Cutline\\shell", "", "ours"),
                           value("Software\\Classes\\Cutline2", "", "x")});
        REQUIRE(merged.size() == 2);
        CHECK(merged[1].get("key") == "Software\\Classes\\Cutline2");
    }
}

TEST_CASE("an undo list with a wrong count or stray keys is read as far as it goes")
{
    Config undo = undo_from_entries({service("A"), service("B")});
    undo.set("count", "9000000000000000000");
    undo.set("x.kind", "service");
    undo.set("-1.kind", "service");
    CHECK(undo_entries(undo).size() == 2);
    undo.set("count", "-5");
    CHECK(undo_entries(undo).empty());
}

TEST_CASE("a value that somebody changed between install and update")
{
    // Without an update the uninstall restores the state from before the
    // install whatever is there. With one it does the same.
    const Sandbox box;
    box.write(kVendor, L"Handler", L"original");
    box.install("1", handler("cutline"));
    box.write(kVendor, L"Handler", L"changed");
    SUBCASE("without an update") {}
    SUBCASE("with an update") { box.install("2", handler("cutline")); }
    SUBCASE("with an update that has no such action")
    {
        box.install("2", {});
        CHECK(box.read(kVendor, L"Handler") == "changed");
    }
    box.uninstall();
    CHECK(box.read(kVendor, L"Handler") == "original");
}

TEST_CASE("what others add to PATH outlives the uninstall")
{
    const Sandbox box;
    const std::string dir = to_utf8(box.dir);
    box.write(kEnvironment, L"Path", L"C:\\Tools;;C:\\Bin;");

    SUBCASE("nothing added, so it is exactly as before")
    {
        box.install("1", path_append("{InstallDir}"));
        box.install("2", path_append("{InstallDir}"));
        box.uninstall();
        CHECK(box.read(kEnvironment, L"Path") == "C:\\Tools;;C:\\Bin;");
    }
    SUBCASE("added before the update")
    {
        box.install("1", path_append("{InstallDir}"));
        box.write(kEnvironment, L"Path", L"C:\\Tools;C:\\Bin;" + box.dir + L";C:\\Other");
        box.install("2", path_append("{InstallDir}"));
        box.uninstall();
        CHECK(box.read(kEnvironment, L"Path") == "C:\\Tools;C:\\Bin;C:\\Other");
    }
    SUBCASE("over a record of v0.4.1")
    {
        box.install("1", path_append("{InstallDir}"));
        box.make_record_old();
        box.write(kEnvironment, L"Path", L"C:\\Tools;C:\\Bin;C:\\Other;" + box.dir);
        SUBCASE("with the same action") { box.install("2", path_append("{InstallDir}")); }
        SUBCASE("without the action") { box.install("2", {}); }
        box.uninstall();
        CHECK(box.read(kEnvironment, L"Path") == "C:\\Tools;C:\\Bin;C:\\Other");
    }
    SUBCASE("over a record of v0.4.1 whose entry has been taken out by hand")
    {
        box.install("1", path_append("{InstallDir}"));
        box.make_record_old();
        box.write(kEnvironment, L"Path", L"C:\\Tools;C:\\Other");
        box.install("2", {});
        box.uninstall();
        CHECK(box.read(kEnvironment, L"Path") == "C:\\Tools;C:\\Other");
    }
    SUBCASE("the folder has another name in the new version")
    {
        box.install("1", path_append("{InstallDir}\\bin"));
        box.make_record_old();
        box.install("2", path_append("{InstallDir}\\tools"));
        CHECK(box.read(kEnvironment, L"Path") ==
              "C:\\Tools;C:\\Bin;" + dir + "\\bin;" + dir + "\\tools");
        box.uninstall();
        CHECK(box.read(kEnvironment, L"Path") == "C:\\Tools;;C:\\Bin;");
    }
    SUBCASE("two folders in one action")
    {
        box.install("1", path_append("{InstallDir};C:\\Bin"));
        box.uninstall();
        CHECK(box.read(kEnvironment, L"Path").find(dir) == std::string::npos);
        CHECK(box.read(kEnvironment, L"Path").find("C:\\Bin") != std::string::npos);
    }
}

TEST_CASE("a PATH that did not exist is gone again")
{
    const Sandbox box;
    box.install("1", path_append("{InstallDir}"));
    box.install("2", path_append("{InstallDir}"));
    box.uninstall();
    CHECK(box.read(kEnvironment, L"Path") == "(missing)");
}

TEST_CASE("an updated record still has what an older uninstaller reads")
{
    // Up to v0.4.1 an uninstall knows only these keys, and restores prior.
    const Sandbox box;
    box.write(kEnvironment, L"Path", L"C:\\Tools");
    box.install("1", path_append("{InstallDir}"));
    box.install("2", path_append("{InstallDir}"));
    box.make_record_old();
    box.uninstall();
    CHECK(box.read(kEnvironment, L"Path") == "C:\\Tools");
}

TEST_CASE("a failed update leaves the installed version as it was")
{
    const Sandbox box;
    box.write(kVendor, L"Handler", L"original");
    box.write(kEnvironment, L"Path", L"C:\\Tools");

    Settings settings = handler("cutline {Version}");
    settings.insert(settings.end(), kAssociation.begin(), kAssociation.end());
    settings.push_back({"actions.1.type", "path_append"});
    settings.push_back({"actions.1.value", "{InstallDir}"});
    box.install("1", settings);

    const std::vector<uint8_t> record = box.manifest_bytes();
    REQUIRE_FALSE(record.empty());
    const std::wstring command = kClasses + L"\\Cutline.Test\\shell\\open\\command";
    const std::string opens = box.read(command, L"");
    REQUIRE(opens == to_utf8(box.dir) + "\\cutline.exe --v1");

    CHECK_FALSE(box.try_install("2", failing(settings)).is_ok());

    CHECK(box.manifest_bytes() == record);
    CHECK(box.read(kVendor, L"Handler") == "cutline 1");
    CHECK(box.read(kEnvironment, L"Path") == "C:\\Tools;" + to_utf8(box.dir));
    CHECK(box.read(command, L"") == opens);
    CHECK(box.has_value(kClasses + L"\\.cutlinetest\\OpenWithProgids", L"Cutline.Test"));
    CHECK(box.read(kArp, L"DisplayVersion") == "1");

    box.uninstall();
    CHECK(box.read(kVendor, L"Handler") == "original");
    CHECK(box.read(kEnvironment, L"Path") == "C:\\Tools");
    CHECK(box.read(command, L"") == "(missing)");
}

TEST_CASE("a failed first install leaves no record for the next one")
{
    const Sandbox box;
    CHECK_FALSE(box.try_install("1", failing(handler("cutline"))).is_ok());
    CHECK(box.manifest_bytes().empty());

    box.write(kVendor, L"Handler", L"set since");
    box.install("1", handler("cutline"));
    box.uninstall();
    CHECK(box.read(kVendor, L"Handler") == "set since");
}

TEST_CASE("a record that is damaged or missing is no reason not to update")
{
    const Sandbox box;
    box.install("1", handler("cutline 1"));
    SUBCASE("damaged")
    {
        REQUIRE(write_whole_file(box.manifest, std::vector<uint8_t>{'?', '?'}).is_ok());
    }
    SUBCASE("missing") { REQUIRE(DeleteFileW(box.manifest.c_str())); }

    box.install("2", handler("cutline 2"));
    box.uninstall();
    // All that this install could know.
    CHECK(box.read(kVendor, L"Handler") == "cutline 1");
}

TEST_CASE("a damaged record is put back by a failed update")
{
    const Sandbox box;
    box.install("1", {});
    const std::vector<uint8_t> damaged = {'?', '?'};
    REQUIRE(write_whole_file(box.manifest, damaged).is_ok());
    CHECK_FALSE(box.try_install("2", failing({})).is_ok());
    CHECK(box.manifest_bytes() == damaged);
}
