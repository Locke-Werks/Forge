#include "ops.h"

#include <windows.h>

#include <objbase.h>
#include <propkey.h>
#include <propvarutil.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <set>

#include "actions.h"
#include "folders.h"
#include "journal.h"
#include "services.h"
#include "undo.h"
#include "hooks.h"
#include "lwi/options.h"
#include "lwi/win_file.h"

namespace lwi::stub
{
namespace
{

constexpr const wchar_t* kUninstallPath =
    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\";

constexpr const wchar_t* kManifestName = L"install.manifest";

Status ensure_directory(const std::wstring& path)
{
    const std::wstring full = long_path(path);
    if (CreateDirectoryW(full.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS)
    {
        return Status::ok();
    }
    if (GetLastError() != ERROR_PATH_NOT_FOUND)
    {
        return Status::error(Code::IoError, win32_message("CreateDirectoryW", GetLastError()));
    }

    const size_t slash = path.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash < 3)
    {
        return Status::error(Code::IoError, "cannot create directory: " + to_utf8(path));
    }
    if (Status s = ensure_directory(path.substr(0, slash)); !s)
    {
        return s;
    }
    if (!CreateDirectoryW(full.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
    {
        return Status::error(Code::IoError, win32_message("CreateDirectoryW", GetLastError()));
    }
    return Status::ok();
}

HKEY scope_root(Scope scope)
{
    return scope == Scope::Machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
}

/// KEY_WOW64_64KEY is passed deliberately and only here.
///
/// The Uninstall key inherits WOW64 redirection from HKLM\SOFTWARE, so a
/// 32-bit view would put the entry somewhere Settings does not look. Most of
/// the other keys an installer touches (App Paths, SOFTWARE\Classes,
/// RegisteredApplications) are Shared on Windows 7 and later, where forcing a
/// view invites the opposite error of assuming two views exist.
Status reg_create(HKEY root, const std::wstring& subkey, HKEY& out)
{
    const LSTATUS rc = RegCreateKeyExW(root, subkey.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
                                       KEY_WRITE | KEY_WOW64_64KEY, nullptr, &out, nullptr);
    if (rc != ERROR_SUCCESS)
    {
        return Status::error(Code::IoError,
                             win32_message("RegCreateKeyExW", static_cast<DWORD>(rc)));
    }
    return Status::ok();
}

void reg_set_string(HKEY key, const wchar_t* name, const std::wstring& value)
{
    if (value.empty())
    {
        return;
    }
    RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                   static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
}

void reg_set_dword(HKEY key, const wchar_t* name, DWORD value)
{
    RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
}

std::wstring today_stamp()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[16]{};
    swprintf_s(buf, L"%04u%02u%02u", st.wYear, st.wMonth, st.wDay);
    return buf;
}

std::wstring quote(const std::wstring& s)
{
    return L"\"" + s + L"\"";
}

/// One place that turns hook outcomes into operator-visible warnings, so the
/// phases cannot describe the same failure three different ways.
///
/// A per-user hook names the account it ran as. "hook configure failed" and
/// "hook configure failed as CONTOSO\\jhancuff" are the same sentence until you
/// are the one reading it off a machine where the wrong profile got written.
void report_hooks(const std::vector<HookOutcome>& outcomes, std::vector<std::string>* warnings)
{
    if (warnings == nullptr)
    {
        return;
    }
    for (const HookOutcome& outcome : outcomes)
    {
        if (outcome.ok)
        {
            continue;
        }
        std::string where = "hook " + outcome.id;
        if (outcome.context == HookContext::User)
        {
            where += " (as ";
            where += outcome.account.empty() ? "the interactive user" : outcome.account;
            where += ")";
        }
        warnings->push_back(where + ": " + outcome.detail);
    }
}

/// What actually happened to one file, so the caller can say so. Removal is
/// best effort by design: a locked file must not fail the whole uninstall. What
/// it must not do is pass for a removal.
enum class Removal
{
    Gone,     ///< deleted, or was never there
    AtReboot, ///< locked, but the delete is queued for the next restart
    Blocked,  ///< locked, and nothing could be queued
};

Removal delete_tree_entry(const std::wstring& path)
{
    const std::wstring full = long_path(path);
    if (DeleteFileW(full.c_str()))
    {
        return Removal::Gone;
    }
    const DWORD err = GetLastError();
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
    {
        return Removal::Gone;
    }

    // Read-only files are ours to clear: we wrote them.
    if (err == ERROR_ACCESS_DENIED)
    {
        SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileW(full.c_str()))
        {
            return Removal::Gone;
        }
    }

    // Still locked, most often because the file is running or an antivirus
    // scanner holds a handle. Defer rather than fail the whole uninstall.
    //
    // That queue is PendingFileRenameOperations under HKLM, which an unelevated
    // per-user uninstall cannot write to, so this call is the one that fails on
    // exactly the installs least likely to be elevated. Its result was thrown
    // away and the function returned success either way, which is how a locked
    // file came to be left on disk by an uninstaller reporting that it was done.
    if (MoveFileExW(full.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT))
    {
        return Removal::AtReboot;
    }
    return Removal::Blocked;
}

bool exists(const std::wstring& path)
{
    return GetFileAttributesW(long_path(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

/// A reparse point that stands for another place, as a junction or a symbolic
/// link does. Other reparse points, a OneDrive folder among them, hold their own
/// content and are ordinary directories here.
bool is_link_entry(const WIN32_FIND_DATAW& find)
{
    return (find.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
           (find.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
           IsReparseTagNameSurrogate(find.dwReserved0);
}

struct NoCaseLess
{
    bool operator()(const std::wstring& a, const std::wstring& b) const
    {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    }
};
using PathSet = std::set<std::wstring, NoCaseLess>;

/// Removes the directories the install created, those that are empty.
///
/// The parents of every recorded path count as recorded. The manifest names only
/// the directory a file is in, so for "a\b\c.txt" it holds "a\b" and not "a".
void remove_recorded_directories(const std::wstring& install_dir, const InstallRecord& record)
{
    PathSet found;
    const auto add_parents = [&found](const std::wstring& path) {
        for (size_t slash = path.find(L'\\'); slash != std::wstring::npos;
             slash = path.find(L'\\', slash + 1))
        {
            found.insert(path.substr(0, slash));
        }
    };
    for (const std::wstring& file : record.files)
    {
        add_parents(file);
    }
    for (const std::wstring& dir : record.directories)
    {
        add_parents(dir + L"\\");
    }

    // Deepest first, so a parent is only attempted once its children are gone.
    std::vector<std::wstring> dirs(found.begin(), found.end());
    std::sort(dirs.begin(), dirs.end(),
              [](const std::wstring& a, const std::wstring& b) { return a.size() > b.size(); });
    for (const std::wstring& dir : dirs)
    {
        // A link is not the directory the install created, and removing it
        // succeeds however full its target is.
        if (link_on_the_way(install_dir, dir + L"\\").empty())
        {
            RemoveDirectoryW(long_path(install_dir + L"\\" + dir).c_str());
        }
    }
}

/// Collects what is in a directory, up to one entry more than limit so the
/// caller can tell that there is more. A directory is named only when it is
/// empty, unreadable or a link; otherwise its contents are. Returns false when
/// nothing was found.
bool list_contents(const std::wstring& root, const std::wstring& relative, const PathSet& skip,
                   size_t limit, std::vector<std::wstring>& out)
{
    WIN32_FIND_DATAW find{};
    const HANDLE handle =
        FindFirstFileW(long_path(root + L"\\" + relative + L"*").c_str(), &find);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    bool any = false;
    do
    {
        const std::wstring name = find.cFileName;
        if (name == L"." || name == L"..")
        {
            continue;
        }
        any = true;
        const std::wstring child = relative + name;
        if (skip.count(child) != 0)
        {
            continue;
        }
        const bool descend = (find.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                             !is_link_entry(find);
        if (!descend || !list_contents(root, child + L"\\", skip, limit, out))
        {
            out.push_back(child);
        }
    } while (out.size() <= limit && FindNextFileW(handle, &find));
    FindClose(handle);
    return any;
}

/// True when there is a file or a link somewhere below. Empty directories do not
/// count.
bool holds_files(const std::wstring& path)
{
    WIN32_FIND_DATAW find{};
    const HANDLE handle = FindFirstFileW(long_path(path + L"\\*").c_str(), &find);
    if (handle == INVALID_HANDLE_VALUE)
    {
        // Unreadable is not empty.
        return GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND;
    }
    bool found = false;
    do
    {
        const std::wstring name = find.cFileName;
        if (name == L"." || name == L"..")
        {
            continue;
        }
        found = (find.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
                is_link_entry(find) || holds_files(path + L"\\" + name);
    } while (!found && FindNextFileW(handle, &find));
    FindClose(handle);
    return found;
}

/// Splits what is directly in the meta directory into the folders of originals
/// that an undo could not put back, and everything else.
///
/// The originals are not Forge's to delete although they are in its folder: an
/// install may have written over a file that was there before the product.
void sort_meta(const std::wstring& meta, std::vector<std::wstring>& kept,
               std::vector<std::wstring>& other)
{
    if (is_directory_link(meta))
    {
        return;
    }
    WIN32_FIND_DATAW find{};
    const HANDLE handle = FindFirstFileW(long_path(meta + L"\\*").c_str(), &find);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return;
    }
    do
    {
        const std::wstring name = find.cFileName;
        if (name == L"." || name == L"..")
        {
            continue;
        }
        const std::wstring path = meta + L"\\" + name;
        const bool is_kept = (find.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                             !is_link_entry(find) &&
                             _wcsnicmp(name.c_str(), kKeptPrefix, wcslen(kKeptPrefix)) == 0 &&
                             holds_files(path);
        (is_kept ? kept : other).push_back(path);
    } while (FindNextFileW(handle, &find));
    FindClose(handle);
}

/// Adds what an earlier version recorded and this one no longer ships, so the
/// next uninstall still removes it. Nothing is deleted here.
///
/// Only from the record, never from what is on disk: a file nobody recorded is
/// not Forge's. And only from a record of this product, because two products can
/// have been pointed at one directory.
void carry_over(const std::wstring& install_dir, const InstallRecord& previous,
                InstallRecord& record)
{
    if (_wcsicmp(previous.arp_key.c_str(), record.arp_key.c_str()) != 0)
    {
        return;
    }

    const auto is_file = [](const std::wstring& path) {
        const DWORD attributes = GetFileAttributesW(long_path(path).c_str());
        return attributes != INVALID_FILE_ATTRIBUTES &&
               (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
    };
    const auto merge = [](const std::vector<std::wstring>& from, std::vector<std::wstring>& to,
                          const auto& wanted) {
        PathSet known(to.begin(), to.end());
        for (const std::wstring& entry : from)
        {
            if (wanted(entry) && known.insert(entry).second)
            {
                to.push_back(entry);
            }
        }
    };

    // An entry whose file is gone is dropped. Whatever turns up under that name
    // later is somebody else's.
    merge(previous.files, record.files, [&](const std::wstring& relative) {
        return is_file(install_dir + L"\\" + relative);
    });
    merge(previous.directories, record.directories, [&](const std::wstring& relative) {
        return exists(install_dir + L"\\" + relative);
    });
    merge(previous.shortcuts, record.shortcuts, is_file);
    record.undo = carry_over_undo(previous.undo, record.undo);
}

std::string kept_message(const std::vector<std::wstring>& kept)
{
    std::string text = "these files from before the interrupted or failed install could not be put"
                       " back, and are kept at:";
    for (const std::wstring& path : kept)
    {
        text += "\n  " + to_utf8(path);
    }
    return text;
}

} // namespace

Status fault_check(uint32_t step)
{
    const auto read_step = [](const wchar_t* name, uint32_t& out) {
        wchar_t buffer[32]{};
        const DWORD n = GetEnvironmentVariableW(name, buffer, static_cast<DWORD>(std::size(buffer)));
        if (n == 0 || n >= std::size(buffer))
        {
            return false;
        }
        out = static_cast<uint32_t>(_wtoi(buffer));
        return true;
    };

    uint32_t target = 0;
    if (read_step(L"LWI_FAULT_KILL", target) && target == step)
    {
        // No unwinding, no destructors, no journal commit. This is what a power
        // loss looks like from the filesystem's point of view.
        TerminateProcess(GetCurrentProcess(), 1);
    }

    if (read_step(L"LWI_FAULT_INJECT", target) && target == step)
    {
        return Status::error(Code::IoError,
                             "deliberate fault injected at step " + std::to_string(step));
    }

    return Status::ok();
}

bool is_directory_link(const std::wstring& path)
{
    WIN32_FIND_DATAW find{};
    const HANDLE handle = FindFirstFileW(long_path(path).c_str(), &find);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    FindClose(handle);
    return is_link_entry(find);
}

std::wstring link_on_the_way(const std::wstring& install_dir, const std::wstring& relative)
{
    for (size_t slash = relative.find(L'\\'); slash != std::wstring::npos;
         slash = relative.find(L'\\', slash + 1))
    {
        std::wstring dir = install_dir + L"\\" + relative.substr(0, slash);
        if (is_directory_link(dir))
        {
            return dir;
        }
    }
    return {};
}

void remove_directory_tree(const std::wstring& path)
{
    if (is_directory_link(path))
    {
        RemoveDirectoryW(long_path(path).c_str());
        return;
    }

    WIN32_FIND_DATAW find{};
    const HANDLE handle = FindFirstFileW(long_path(path + L"\\*").c_str(), &find);
    if (handle != INVALID_HANDLE_VALUE)
    {
        do
        {
            const std::wstring name = find.cFileName;
            if (name == L"." || name == L"..")
            {
                continue;
            }
            const std::wstring child = path + L"\\" + name;
            if ((find.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            {
                // Checks for a link itself, before it looks inside.
                remove_directory_tree(child);
            }
            else
            {
                SetFileAttributesW(long_path(child).c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(long_path(child).c_str());
            }
        } while (FindNextFileW(handle, &find));
        FindClose(handle);
    }
    RemoveDirectoryW(long_path(path).c_str());
}

Status ensure_directory_exists(const std::wstring& path)
{
    return ensure_directory(path);
}

InstallPlan plan_from_config(const Config& config, const std::wstring& install_dir_override)
{
    InstallPlan plan;
    plan.scope = config.get("install.scope") == "user" ? Scope::User : Scope::Machine;
    plan.product = to_wide(config.get("product.name", "Application"));
    plan.version = to_wide(config.get("product.version"));
    plan.publisher = to_wide(config.get("product.publisher", "Locke Werks"));
    plan.upgrade_code = to_wide(config.get("product.upgrade_code"));
    plan.aumid = to_wide(config.get("product.aumid"));
    plan.url_about = to_wide(config.get("product.url"));
    plan.install_dir = install_dir_override;

    const size_t option_count = config.array_size("options");
    for (size_t i = 0; i < option_count; ++i)
    {
        const std::string prefix = "options." + std::to_string(i) + ".";
        InstallOption option;
        option.id = std::string(config.get(prefix + "id"));
        if (option.id.empty())
        {
            continue;
        }
        option.label = to_wide(config.get(prefix + "label", option.id));
        option.detail = to_wide(config.get(prefix + "detail"));
        // Omitting `default` means on. An option a product bothered to declare
        // is one it wants, and this matches what every other installer does with
        // a component list.
        option.selected = config.get_bool(prefix + "default", true);
        plan.options.push_back(std::move(option));
    }
    return plan;
}

bool option_selected(const InstallPlan& plan, std::string_view id)
{
    for (const InstallOption& option : plan.options)
    {
        if (option.id == id)
        {
            return option.selected;
        }
    }
    return false;
}

bool when_satisfied(const Config& config, const std::string& prefix, const InstallPlan& plan)
{
    // The terms are views into the config's own storage, which outlives this.
    const std::string_view expression = config.get(prefix + "when");

    for (const WhenTerm& term : when_terms(expression))
    {
        if (term.id.empty())
        {
            continue;
        }
        if (option_selected(plan, term.id) == term.negated)
        {
            return false;
        }
    }
    return true;
}

Status InstallRecord::save(const std::wstring& install_dir) const
{
    // Reuses the config codec rather than inventing a second serialisation.
    // One format means one parser and one set of bounds checks to get right.
    Config manifest;
    manifest.set("scope", scope == Scope::Machine ? "machine" : "user");
    manifest.set("arp_key", to_utf8(arp_key));
    manifest.set("product", to_utf8(product));
    manifest.set("version", to_utf8(version));

    manifest.set("files.count", std::to_string(files.size()));
    for (size_t i = 0; i < files.size(); ++i)
    {
        manifest.set("files." + std::to_string(i), to_utf8(files[i]));
    }
    manifest.set("dirs.count", std::to_string(directories.size()));
    for (size_t i = 0; i < directories.size(); ++i)
    {
        manifest.set("dirs." + std::to_string(i), to_utf8(directories[i]));
    }
    manifest.set("shortcuts.count", std::to_string(shortcuts.size()));
    for (size_t i = 0; i < shortcuts.size(); ++i)
    {
        manifest.set("shortcuts." + std::to_string(i), to_utf8(shortcuts[i]));
    }

    // Uninstall hooks keep their original key names so the loaded manifest can
    // be handed straight to run_hooks without a translation step that could
    // disagree with the installer's own reading of the same config.
    for (const auto& [key, value] : hooks.entries())
    {
        manifest.set(key, value);
    }
    for (const auto& [key, value] : undo.entries())
    {
        manifest.set("undo." + key, value);
    }

    // Keyed by id rather than by index, because an id survives the product
    // reordering its option list between versions and an index does not.
    // lwforge keeps ids free of dots so the key stays unambiguous.
    for (const InstallOption& option : options)
    {
        manifest.set("options." + option.id, option.selected ? "true" : "false");
    }

    std::vector<uint8_t> blob;
    if (Status s = manifest.encode(blob); !s)
    {
        return s;
    }

    const std::wstring meta = install_dir + L"\\" + kMetaDir;
    if (Status s = ensure_directory(meta); !s)
    {
        return s;
    }
    return write_whole_file(meta + L"\\" + kManifestName, blob);
}

Status InstallRecord::load(const std::wstring& install_dir)
{
    std::vector<uint8_t> blob;
    const std::wstring path = install_dir + L"\\" + kMetaDir + L"\\" + kManifestName;
    if (Status s = read_whole_file(path, blob); !s)
    {
        return Status::error(Code::IoError,
                             "no install manifest at " + to_utf8(path) +
                                 "; refusing to guess what to remove");
    }

    Config manifest;
    if (Status s = manifest.decode(blob); !s)
    {
        return s;
    }

    scope = manifest.get("scope") == "user" ? Scope::User : Scope::Machine;
    arp_key = to_wide(manifest.get("arp_key"));
    // Absent from a manifest written before 0.4.0, which reads back as empty and
    // is exactly what those installs already did. No version gate needed.
    product = to_wide(manifest.get("product"));
    version = to_wide(manifest.get("version"));

    const auto read_list = [&](const char* prefix, std::vector<std::wstring>& out) {
        const int64_t count = manifest.get_int(std::string(prefix) + ".count", 0);
        out.clear();
        for (int64_t i = 0; i < count; ++i)
        {
            out.push_back(to_wide(manifest.get(std::string(prefix) + "." + std::to_string(i))));
        }
    };
    read_list("files", files);
    read_list("dirs", directories);
    read_list("shortcuts", shortcuts);

    for (const auto& [key, value] : manifest.entries())
    {
        if (key.rfind("hooks.", 0) == 0)
        {
            hooks.set(key, value);
        }
        else if (key.rfind("undo.", 0) == 0)
        {
            undo.set(key.substr(5), value);
        }
        else if (key.rfind("options.", 0) == 0)
        {
            InstallOption option;
            option.id = key.substr(8);
            option.selected = value == "true";
            options.push_back(std::move(option));
        }
    }

    return Status::ok();
}

namespace
{

Status write_arp(const InstallPlan& plan, uint64_t size_bytes, InstallRecord& record)
{
    // Keyed by product name rather than by a GUID. Settings shows either, and a
    // readable key is one a support engineer can find without a lookup table.
    record.arp_key = plan.product;

    HKEY key = nullptr;
    if (Status s = reg_create(scope_root(plan.scope), kUninstallPath + record.arp_key, key); !s)
    {
        return s;
    }

    const std::wstring uninstaller =
        plan.install_dir + L"\\" + kMetaDir + L"\\" + kUninstallerName;

    reg_set_string(key, L"DisplayName", plan.product);
    reg_set_string(key, L"DisplayVersion", plan.version);
    reg_set_string(key, L"Publisher", plan.publisher);
    reg_set_string(key, L"InstallLocation", plan.install_dir);
    reg_set_string(key, L"InstallDate", today_stamp());
    reg_set_string(key, L"DisplayIcon", uninstaller + L",0");
    reg_set_string(key, L"UninstallString", quote(uninstaller) + L" /uninstall");
    // QuietUninstallString is what Intune, SCCM and winget actually invoke.
    // Without it they fall back to UninstallString and get an interactive
    // prompt in a session with no one to answer it.
    reg_set_string(key, L"QuietUninstallString", quote(uninstaller) + L" /uninstall /S");
    reg_set_string(key, L"URLInfoAbout", plan.url_about);

    // EstimatedSize is in KILOBYTES. Written in bytes it reports a terabyte and
    // looks like a bug in the product rather than in its installer.
    reg_set_dword(key, L"EstimatedSize", static_cast<DWORD>(size_bytes / 1024));
    reg_set_dword(key, L"NoModify", 1);
    reg_set_dword(key, L"NoRepair", 1);

    RegCloseKey(key);
    return Status::ok();
}

Status create_shortcut(const std::wstring& link_path, const std::wstring& target,
                       const std::wstring& working_dir, const std::wstring& aumid)
{
    IShellLinkW* link = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IShellLinkW, reinterpret_cast<void**>(&link));
    if (FAILED(hr))
    {
        return Status::error(Code::IoError, hresult_message("CoCreateInstance(ShellLink)", hr));
    }

    // SetPath must point at a real, well-formed executable when the target is
    // an .exe. Save resolves the target while writing the link, and a file with
    // an .exe extension that is not a valid PE makes it fail outright with
    // E_FAIL rather than degrade. A target that does not exist at all is fine,
    // which is why this failure mode stays hidden until a payload is present.
    link->SetPath(target.c_str());
    link->SetWorkingDirectory(working_dir.c_str());

    // No SetIconLocation. A shell link with no explicit icon already uses its
    // target's first icon, so pointing it at the target is redundant and only
    // adds another way for Save to fail.

    // The AppUserModelID is what makes a taskbar pin and any toast notification
    // survive an upgrade. It must carry no version component for that reason.
    if (!aumid.empty())
    {
        IPropertyStore* store = nullptr;
        if (SUCCEEDED(link->QueryInterface(IID_IPropertyStore, reinterpret_cast<void**>(&store))))
        {
            PROPVARIANT value{};
            if (SUCCEEDED(InitPropVariantFromString(aumid.c_str(), &value)))
            {
                store->SetValue(PKEY_AppUserModel_ID, value);
                store->Commit();
                PropVariantClear(&value);
            }
            store->Release();
        }
    }

    IPersistFile* file = nullptr;
    hr = link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file));
    if (SUCCEEDED(hr))
    {
        hr = file->Save(link_path.c_str(), TRUE);
        file->Release();
    }
    link->Release();

    if (FAILED(hr))
    {
        return Status::error(Code::IoError, hresult_message("IPersistFile::Save", hr) +
                                                " (target " + to_utf8(target) + ")");
    }
    return Status::ok();
}

/// Writes one payload member to its place in the install directory.
///
/// One function rather than a loop body, because two stages place files now: the
/// pre_install stage puts a hook's own binary down before anything else, and the
/// main loop does the rest. Two copies of the rename-aside and the journalling
/// would be two chances for them to disagree about what rollback has to undo.
///
/// backup_sequence and total_bytes are by reference for the same reason. The
/// sequence keys the backup directory and the rename deliberately refuses to
/// replace an existing destination, so two stages counting separately would make
/// the second rename fail outright; total_bytes feeds EstimatedSize, which would
/// under-report by whatever the first stage placed.
Status place_member(const ContainerReader& reader, size_t index, const InstallPlan& plan,
                    Journal& journal, InstallRecord& record, uint32_t& backup_sequence,
                    uint64_t& total_bytes)
{
    const std::wstring relative = to_wide(reader.files()[index].path);

    std::vector<uint8_t> contents;
    if (Status s = reader.extract(index, contents); !s)
    {
        return s;
    }

    const std::wstring destination = plan.install_dir + L"\\" + relative;

    const size_t slash = relative.find_last_of(L'\\');
    if (slash != std::wstring::npos)
    {
        const std::wstring relative_dir = relative.substr(0, slash);
        if (GetFileAttributesW(long_path(plan.install_dir + L"\\" + relative_dir).c_str()) ==
            INVALID_FILE_ATTRIBUTES)
        {
            if (Status s = journal.record(JournalOp::DirCreated, relative_dir); !s)
            {
                return s;
            }
        }
        if (Status s = ensure_directory(plan.install_dir + L"\\" + relative_dir); !s)
        {
            return s;
        }
        if (std::find(record.directories.begin(), record.directories.end(), relative_dir) ==
            record.directories.end())
        {
            record.directories.push_back(relative_dir);
        }
    }

    const bool exists =
        GetFileAttributesW(long_path(destination).c_str()) != INVALID_FILE_ATTRIBUTES;

    if (exists)
    {
        // Rename the original aside rather than overwriting it. This is
        // both the rollback copy and the only way to replace a file that is
        // currently running: Windows permits renaming a mapped image, it
        // only forbids unlinking one. MOVEFILE_REPLACE_EXISTING is
        // deliberately NOT passed, because the destination must not exist.
        // Past any saved original an earlier update could not delete because it
        // was still running. Colliding with one fails the rename, and the undo
        // would then put that older file back over the current one.
        std::wstring backup_relative;
        do
        {
            backup_relative = Journal::backup_path_for(relative, backup_sequence++);
        } while (lwi::stub::exists(plan.install_dir + L"\\" + backup_relative));
        const std::wstring backup = plan.install_dir + L"\\" + backup_relative;

        const size_t backup_slash = backup.find_last_of(L'\\');
        if (backup_slash != std::wstring::npos)
        {
            if (Status s = ensure_directory(backup.substr(0, backup_slash)); !s)
            {
                return s;
            }
        }

        if (Status s = journal.record(JournalOp::FileReplaced, relative, backup_relative); !s)
        {
            return s;
        }

        if (!MoveFileExW(long_path(destination).c_str(), long_path(backup).c_str(), 0))
        {
            return Status::error(
                Code::IoError,
                win32_message("MoveFileExW (saving the original of " + to_utf8(relative) + ")",
                              GetLastError()));
        }
    }
    else
    {
        if (Status s = journal.record(JournalOp::FileCreated, relative); !s)
        {
            return s;
        }
    }

    if (Status s = write_whole_file(destination, contents); !s)
    {
        return s;
    }

    record.files.push_back(relative);
    total_bytes += contents.size();
    return Status::ok();
}

} // namespace

std::wstring installed_version(const InstallPlan& plan)
{
    HKEY key = nullptr;
    const std::wstring path = kUninstallPath + plan.product;
    if (RegOpenKeyExW(scope_root(plan.scope), path.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &key) !=
        ERROR_SUCCESS)
    {
        return {};
    }

    wchar_t buffer[128]{};
    DWORD size = sizeof(buffer);
    DWORD type = 0;
    std::wstring version;
    if (RegQueryValueExW(key, L"DisplayVersion", nullptr, &type,
                         reinterpret_cast<BYTE*>(buffer), &size) == ERROR_SUCCESS &&
        type == REG_SZ)
    {
        version = buffer;
    }
    RegCloseKey(key);
    return version;
}

std::wstring installed_location(const InstallPlan& plan)
{
    const std::wstring path = kUninstallPath + plan.product;
    constexpr DWORD kFlags = RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY;
    DWORD size = 0;
    if (RegGetValueW(scope_root(plan.scope), path.c_str(), L"InstallLocation", kFlags, nullptr,
                     nullptr, &size) != ERROR_SUCCESS)
    {
        return {};
    }
    std::wstring value(size / sizeof(wchar_t) + 1, L'\0');
    size = static_cast<DWORD>(value.size() * sizeof(wchar_t));
    if (RegGetValueW(scope_root(plan.scope), path.c_str(), L"InstallLocation", kFlags, nullptr,
                     value.data(), &size) != ERROR_SUCCESS)
    {
        return {};
    }
    value.resize(wcslen(value.c_str()));
    return value;
}

std::vector<std::wstring> fixed_drives()
{
    std::vector<std::wstring> out;
    const DWORD present = GetLogicalDrives();
    for (int i = 0; i < 26; ++i)
    {
        if ((present & (1u << i)) == 0)
        {
            continue;
        }
        const std::wstring drive = std::wstring(1, static_cast<wchar_t>(L'A' + i)) + L":";
        if (GetDriveTypeW((drive + L"\\").c_str()) == DRIVE_FIXED)
        {
            out.push_back(drive);
        }
    }
    return out;
}

std::string settle_install_dir(const std::wstring& recorded,
                               const std::vector<std::wstring>& drives, bool dir_was_given,
                               InstallPlan& plan)
{
    if (recorded.empty() || is_full_path(recorded))
    {
        return {};
    }

    std::vector<std::wstring> found;
    const std::wstring rooted = normalize_path(recorded);
    if (rooted.size() > 1 && rooted[0] == L'\\' && rooted[1] != L'\\')
    {
        for (const std::wstring& drive : drives)
        {
            InstallRecord record;
            // arp_key rather than product, which manifests before 0.4.0 lack.
            if (record.load(drive + rooted) && record.scope == plan.scope &&
                _wcsicmp(record.arp_key.c_str(), plan.product.c_str()) == 0)
            {
                found.push_back(drive + rooted);
            }
        }
    }

    if (found.size() == 1)
    {
        if (!dir_was_given)
        {
            plan.install_dir = found[0];
            return {};
        }
        if (_wcsicmp(normalize_path(plan.install_dir).c_str(), found[0].c_str()) == 0)
        {
            return {};
        }
    }

    std::string note = "An earlier setup recorded its folder as \"" + to_utf8(recorded) +
                       "\", without a drive. ";
    if (found.empty())
    {
        note += "No folder with that installation was found, so nothing was done about it.";
    }
    else
    {
        note += "That copy was left alone in:";
        for (const std::wstring& dir : found)
        {
            note += " " + to_utf8(dir);
        }
        note += ". Delete it by hand if you no longer need it; do not run its uninstaller, which "
                "would remove the entry and shortcuts of this installation.";
    }
    note += " This setup uses " + to_utf8(plan.install_dir) + ".";
    return note;
}

Status run_install(const ContainerReader& reader, const Config& config, const InstallPlan& plan,
                   const ProgressFn& progress, std::vector<std::string>* warnings)
{
    // The caller has checked already. Checked again because from here on every
    // path is built on this one, and without a drive they would all follow the
    // working directory.
    if (!is_full_path(plan.install_dir))
    {
        return Status::error(Code::InvalidArgument,
                             "not a full path: \"" + to_utf8(plan.install_dir) + "\"");
    }

    InstallRecord record;
    record.scope = plan.scope;

    // Before anything is written, the recovery below included. Through a link,
    // an install would replace a file of the same name in whatever folder the
    // link points to, and delete the original once it succeeded.
    for (const FileView& file : reader.files())
    {
        const std::wstring link = link_on_the_way(plan.install_dir, to_wide(file.path));
        if (!link.empty())
        {
            return Status::error(Code::IoError,
                                 to_utf8(link) + " is a link to another folder, and setup does not"
                                                 " write through links inside the install folder."
                                                 " Remove the link, then run setup again");
        }
    }

    if (Status s = ensure_directory(plan.install_dir); !s)
    {
        return s;
    }

    // The journal lives in the meta directory, so that has to exist before the
    // first record is written. It used to be created later, by record.save,
    // which meant journal.begin failed instantly on every install and the whole
    // fault matrix passed vacuously.
    if (Status s = ensure_directory(plan.install_dir + L"\\" + kMetaDir); !s)
    {
        return s;
    }

    // An earlier install that crashed leaves an uncommitted journal. Undo it
    // before touching anything, so this install starts from a known state
    // rather than layering onto a half-written one.
    const Undone recovered = Journal::recover(plan.install_dir);
    if (recovered.journal_kept)
    {
        return Status::error(Code::IoError,
                             "an interrupted install could not be undone completely. Close whatever"
                             " is using the files, then run setup again. " +
                                 kept_message(recovered.kept));
    }
    if (recovered.records != 0 && warnings != nullptr)
    {
        warnings->push_back("rolled back " + std::to_string(recovered.records) +
                            " operations from an interrupted install");
    }
    if (!recovered.kept.empty() && warnings != nullptr)
    {
        warnings->push_back(kept_message(recovered.kept));
    }

    // What the version being replaced installed. Read now, because save writes
    // over it. No manifest is the ordinary case of a first install.
    InstallRecord previous;
    const bool has_previous = previous.load(plan.install_dir).is_ok();

    // The same as it is on disk, readable or not, for a failure after the new
    // one has been written.
    const std::wstring manifest_path =
        plan.install_dir + L"\\" + kMetaDir + L"\\" + kManifestName;
    std::vector<uint8_t> previous_manifest;
    const bool had_manifest = read_whole_file(manifest_path, previous_manifest).is_ok();
    bool manifest_written = false;

    // What a failed update has to put back, beyond what undoing it restores.
    RegistrySnapshot installed;
    if (has_previous && _wcsicmp(previous.arp_key.c_str(), plan.product.c_str()) == 0)
    {
        name_path_entries(config, plan, previous.undo);
        snapshot_associations(previous.undo, installed);
        installed.add_tree(scope_root(previous.scope), kUninstallPath + previous.arp_key);
    }

    Journal journal;
    if (Status s = journal.begin(plan.install_dir); !s)
    {
        return s;
    }

    // Every failure past this point unwinds. Declared once here rather than
    // repeated at each return, because the one path that forgets to roll back
    // is the one that leaves a machine broken.
    // One place that knows how to unwind everything, so no failure path can
    // forget a category. Shortcuts were the category it forgot: files rolled
    // back and registry values reverted while a Start Menu entry pointing at a
    // deleted directory survived every failed install.
    const auto abort = [&](Status status) {
        for (const std::wstring& shortcut : record.shortcuts)
        {
            delete_tree_entry(shortcut);
        }
        revert_associations(record);
        revert_services(record);
        revert_actions(record);
        installed.restore();
        if (manifest_written)
        {
            // Left in place it would describe an install that does not exist,
            // and the next one would take its undo state over.
            if (had_manifest)
            {
                write_whole_file(manifest_path, previous_manifest);
            }
            else
            {
                DeleteFileW(long_path(manifest_path).c_str());
            }
        }
        const Undone undone = journal.rollback();
        if (!undone.kept.empty())
        {
            return Status::error(status.code(),
                                 status.message() + "\n" + kept_message(undone.kept));
        }
        return status;
    };

    const std::vector<FileView>& files = reader.files();
    uint64_t total_bytes = 0;
    uint32_t backup_sequence = 0;
    uint32_t step = 0;

    // The pre_install stage. Placing a hook's own binary and running it before
    // any other payload file is written is the only way for a product to stop
    // its running self before the files under it are replaced.
    //
    // After Journal::recover, because a previous crashed install may have left a
    // half-replaced binary and running that is worse than running nothing. After
    // journal.begin, because these writes have to be recoverable like any other:
    // a crash between placing the binary and committing would otherwise leave a
    // new image over an old install with nothing to undo it.
    std::vector<bool> pre_written(files.size(), false);
    {
        const size_t pre_count = config.array_size(phase_key(Phase::PreInstall));
        for (size_t i = 0; i < pre_count; ++i)
        {
            const std::string prefix =
                std::string(phase_key(Phase::PreInstall)) + "." + std::to_string(i) + ".";

            // Evaluated here as well as in run_hooks, through the same function
            // so the two cannot disagree. A hook the user declined must not have
            // its binary placed early: that would reorder the extraction and
            // journal a write for something that never runs.
            if (!when_satisfied(config, prefix, plan))
            {
                continue;
            }

            std::string why;
            const std::string member =
                hook_payload_member(std::string(config.get(prefix + "run")), why);
            if (member.empty())
            {
                // run_hooks reports this as the hook's own failure a moment from
                // now, with the reason and the vital rule applied. Placing
                // nothing is the only thing to do here.
                continue;
            }

            const auto found = std::find_if(files.begin(), files.end(), [&](const FileView& file) {
                return file.path == member;
            });
            if (found == files.end())
            {
                continue;
            }

            const size_t index = static_cast<size_t>(std::distance(files.begin(), found));
            if (pre_written[index])
            {
                continue;
            }

            if (Status s = fault_check(step++); !s)
            {
                return abort(s);
            }
            if (progress && !progress(0.0f, to_wide(member)))
            {
                return abort(Status::error(Code::InvalidArgument, "cancelled"));
            }
            if (Status s = place_member(reader, index, plan, journal, record, backup_sequence,
                                        total_bytes);
                !s)
            {
                return abort(s);
            }
            pre_written[index] = true;
        }

        std::vector<HookOutcome> hook_outcomes;
        // Said out loud, because a hook that stops a service can sit here for
        // half a minute and a progress bar frozen at zero reads as a hang.
        if (progress)
        {
            progress(0.0f, L"Preparing");
        }
        const bool ok = run_hooks(Phase::PreInstall, config, plan, hook_outcomes);
        report_hooks(hook_outcomes, warnings);
        if (!ok)
        {
            return abort(Status::error(Code::IoError, "a required pre_install hook failed"));
        }
    }

    for (size_t i = 0; i < files.size(); ++i)
    {
        // Already on disk, placed by the stage above. Writing it a second time
        // would journal a FileReplaced whose saved original is the copy this
        // same install just made, so rollback would restore the new file over
        // itself and leave the real original in a backup nothing points at.
        if (pre_written[i])
        {
            continue;
        }

        const std::wstring relative = to_wide(files[i].path);
        if (progress && !progress(static_cast<float>(i) / static_cast<float>(files.size()),
                                  relative))
        {
            return abort(Status::error(Code::InvalidArgument, "cancelled"));
        }

        if (Status s = fault_check(step++); !s)
        {
            return abort(s);
        }

        if (Status s = place_member(reader, i, plan, journal, record, backup_sequence, total_bytes);
            !s)
        {
            return abort(s);
        }
    }

    if (Status s = fault_check(step++); !s)
    {
        return abort(s);
    }

    // Files are on disk. This is the first point a product's own code can run.
    {
        std::vector<HookOutcome> hook_outcomes;
        const bool ok = run_hooks(Phase::PostExtract, config, plan, hook_outcomes);
        report_hooks(hook_outcomes, warnings);
        if (!ok)
        {
            return abort(Status::error(Code::IoError, "a required post_extract hook failed"));
        }
    }

    {
        std::vector<HookOutcome> hook_outcomes;
        const bool ok = run_hooks(Phase::PreRegister, config, plan, hook_outcomes);
        report_hooks(hook_outcomes, warnings);
        if (!ok)
        {
            return abort(Status::error(Code::IoError, "a required pre_register hook failed"));
        }
    }

    // Shortcuts. Created from the declarative action list, and every one that
    // lands is recorded so uninstall removes exactly these and nothing else.
    const size_t action_count = config.array_size("actions");
    for (size_t i = 0; i < action_count; ++i)
    {
        const std::string prefix = "actions." + std::to_string(i) + ".";
        if (config.get(prefix + "type") != "shortcut")
        {
            continue;
        }
        if (!when_satisfied(config, prefix, plan))
        {
            continue;
        }

        std::wstring target = to_wide(config.get(prefix + "target"));
        const size_t token = target.find(L"{InstallDir}");
        if (token != std::wstring::npos)
        {
            target.replace(token, wcslen(L"{InstallDir}"), plan.install_dir);
        }

        const std::string where = std::string(config.get(prefix + "where", "common_programs"));
        std::wstring folder;
        if (where == "desktop")
        {
            folder = create_known_folder(plan.scope == Scope::Machine ? FOLDERID_PublicDesktop
                                                                     : FOLDERID_Desktop);
        }
        else
        {
            folder = create_known_folder(plan.scope == Scope::Machine ? FOLDERID_CommonPrograms
                                                                     : FOLDERID_Programs);
        }

        const std::wstring name = to_wide(config.get(prefix + "name", config.get("product.name")));
        if (folder.empty())
        {
            if (warnings != nullptr)
            {
                warnings->push_back("shortcut " + to_utf8(name) + ": Windows could not say where " +
                                    where + " is for this account");
            }
            continue;
        }

        const std::wstring link = folder + L"\\" + name + L".lnk";

        // A failed shortcut is not a failed install: the product is on disk and
        // usable. It is still reported, because an install that quietly does
        // not produce the Start Menu entry it was asked for looks to the user
        // like an install that did not happen.
        if (Status s = create_shortcut(link, target, plan.install_dir, plan.aumid); s)
        {
            record.shortcuts.push_back(link);
        }
        else if (warnings != nullptr)
        {
            warnings->push_back("shortcut " + to_utf8(link) + ": " + s.message());
        }
    }

    if (Status s = apply_actions(config, plan, record, warnings); !s)
    {
        return abort(s);
    }

    if (Status s = apply_services(config, plan, record, warnings); !s)
    {
        return abort(s);
    }

    if (Status s = apply_associations(config, plan, record, warnings); !s)
    {
        return abort(s);
    }

    if (Status s = fault_check(step++); !s)
    {
        return abort(s);
    }

    if (Status s = write_arp(plan, total_bytes, record); !s)
    {
        return abort(s);
    }

    for (const auto& [key, value] : config.entries())
    {
        // The trailing dot matters: without it a key such as
        // hooks.pre_uninstall_extra would be copied into the manifest as though
        // it were part of this phase.
        if (key.rfind("hooks.pre_uninstall.", 0) == 0 ||
            key.rfind("hooks.post_uninstall.", 0) == 0)
        {
            record.hooks.set(key, value);
        }
    }
    record.options = plan.options;
    record.product = plan.product;
    record.version = plan.version;

    // On a copy, because a failure after this deletes the shortcuts in record,
    // and those of the previous version are not this install's to undo.
    InstallRecord manifest = record;
    if (has_previous)
    {
        carry_over(plan.install_dir, previous, manifest);
    }

    manifest_written = true;
    if (Status s = manifest.save(plan.install_dir); !s)
    {
        return abort(s);
    }

    {
        std::vector<HookOutcome> hook_outcomes;
        const bool ok = run_hooks(Phase::PostInstall, config, plan, hook_outcomes);
        report_hooks(hook_outcomes, warnings);
        if (!ok)
        {
            return abort(Status::error(Code::IoError, "a required post_install hook failed"));
        }
    }

    // Nothing can unwind past this point: the saved originals are gone and the
    // install is the state of record.
    if (Status s = journal.commit(); !s)
    {
        return s;
    }

    if (progress)
    {
        progress(1.0f, L"Finishing");
    }
    return Status::ok();
}

Status run_uninstall(const std::wstring& install_dir, std::vector<std::string>* warnings,
                     bool* vital_hook_failed)
{
    // The caller has checked already. Checked again because from here on every
    // path is built on this one, and without a drive they would all follow the
    // working directory.
    if (!is_full_path(install_dir))
    {
        return Status::error(Code::InvalidArgument,
                             "not a full path: \"" + to_utf8(install_dir) + "\"");
    }

    InstallRecord record;
    if (Status s = record.load(install_dir); !s)
    {
        return s;
    }

    InstallPlan plan;
    plan.install_dir = install_dir;
    plan.scope = record.scope;
    // The answers the install was given, so a `when` on an uninstall hook is
    // evaluated against what the user actually chose rather than the defaults.
    plan.options = record.options;
    // Same reasoning for the two tokens: {Product} and {Version} in an uninstall
    // hook's args mean what this install was, not nothing at all.
    plan.product = record.product;
    plan.version = record.version;

    // Reported but never fatal. Refusing to uninstall because the product's own
    // cleanup hook failed leaves the user with something they cannot remove,
    // which is worse than removing it with the cleanup half done. What a failure
    // does change is the exit code, via vital_hook_failed, so a deployment tool
    // is not told a dirty removal was clean.
    const auto uninstall_phase = [&](Phase phase) {
        std::vector<HookOutcome> outcomes;
        const bool ok = run_hooks(phase, record.hooks, plan, outcomes);
        report_hooks(outcomes, warnings);
        for (const HookOutcome& outcome : outcomes)
        {
            if (!outcome.ok && outcome.vital && vital_hook_failed != nullptr)
            {
                *vital_hook_failed = true;
            }
        }
        // run_hooks stops the phase on a vital failure or a digest mismatch and
        // pushes no outcome for the hooks it never reached, so without this the
        // interesting half of the problem is invisible: not that one hook
        // failed, but that the cleanup after it never ran.
        if (!ok && warnings != nullptr)
        {
            warnings->push_back(std::string(phase_key(phase)) +
                                " stopped early; later hooks in this phase did not run");
        }
    };

    uninstall_phase(Phase::PreUninstall);

    // What could not be removed, so the end of this function can say so. A
    // locked file is not a reason to stop, and it is not a reason to keep quiet
    // either: it is the reason the install directory is still on disk after an
    // uninstall that reported success.
    std::vector<std::wstring> at_reboot;
    std::vector<std::wstring> blocked;

    // The one file that is always locked here is this process's own image, and
    // it is the caller's job: relaunch_to_finish removes it from a copy in temp
    // once this process has exited. Reporting it would put a warning on every
    // uninstall that ever runs, which is the fastest way to teach people that
    // these warnings are noise.
    const std::wstring self_image = install_dir + L"\\" + kMetaDir + L"\\" + kUninstallerName;

    const auto remove_file = [&](const std::wstring& path) {
        const Removal outcome = delete_tree_entry(path);
        if (_wcsicmp(path.c_str(), self_image.c_str()) == 0)
        {
            return;
        }
        switch (outcome)
        {
        case Removal::Gone:
            break;
        case Removal::AtReboot:
            at_reboot.push_back(path);
            break;
        case Removal::Blocked:
            blocked.push_back(path);
            break;
        }
    };

    for (const std::wstring& shortcut : record.shortcuts)
    {
        remove_file(shortcut);
    }

    // Everything that is not a file, before the files. A service has to be
    // stopped and deleted while its binary is still on disk, or the delete is
    // deferred to a reboot and the product looks half removed until then.
    revert_associations(record);
    revert_services(record);
    revert_actions(record);

    if (!record.arp_key.empty())
    {
        RegDeleteKeyExW(scope_root(record.scope), (kUninstallPath + record.arp_key).c_str(),
                        KEY_WOW64_64KEY, 0);
    }

    // The last point a post_uninstall hook can run, because the hook is a
    // payload member and a deleted binary cannot be executed. Everything
    // registered is already gone, which is what the phase promises; what is left
    // is the files and the directory holding them.
    uninstall_phase(Phase::PostUninstall);

    // Already named, or about to be removed by finish_uninstall, so not part of
    // what is reported as left behind.
    PathSet accounted = {kMetaDir};

    for (const std::wstring& relative : record.files)
    {
        // Behind a link is a file of the same name in another folder.
        if (!link_on_the_way(install_dir, relative).empty())
        {
            continue;
        }
        const size_t before = at_reboot.size() + blocked.size();
        remove_file(install_dir + L"\\" + relative);
        if (at_reboot.size() + blocked.size() != before)
        {
            accounted.insert(relative);
        }
    }

    remove_recorded_directories(install_dir, record);

    // The manifest stays while a file could not be removed, for finish_uninstall
    // to try once more. The meta directory and the install directory are its job
    // too: the uninstaller is running from inside the first, so its own image
    // cannot be unlinked yet.
    if (accounted.size() == 1)
    {
        remove_file(install_dir + L"\\" + kMetaDir + L"\\" + kManifestName);
    }
    else
    {
        // Undone already. If finish_uninstall never runs, a later install would
        // otherwise carry it over and undo it a second time.
        record.undo = Config{};
        record.save(install_dir);
    }

    // Name them. The uninstaller cannot close whatever holds these, and it is
    // not going to refuse the uninstall over them, so the one useful thing it
    // can do is tell the person standing there which files are still on disk
    // and why. Both lists reach the same places a failed hook does: a message
    // box interactively, and the lwi: warning: log line under /S.
    if (warnings != nullptr)
    {
        for (const std::wstring& path : at_reboot)
        {
            warnings->push_back(to_utf8(path) +
                                " is in use; it will be removed on the next restart");
        }
        for (const std::wstring& path : blocked)
        {
            warnings->push_back(to_utf8(path) +
                                " is in use and could not be removed. Close whatever is using it,"
                                " then delete it by hand");
        }

        // What the user or the product put there. Not a failure, so it changes
        // no exit code, but the folder is still on disk and this says why.
        constexpr size_t kNamed = 10;
        std::vector<std::wstring> left;
        list_contents(install_dir, L"", accounted, kNamed, left);
        if (!left.empty())
        {
            std::string text = to_utf8(install_dir) +
                               " was kept, because it holds files that setup did not install: ";
            for (size_t i = 0; i < left.size() && i < kNamed; ++i)
            {
                text += (i == 0 ? "" : ", ") + to_utf8(left[i]);
            }
            warnings->push_back(text + (left.size() > kNamed ? " and more" : ""));
        }

        std::vector<std::wstring> kept;
        std::vector<std::wstring> other;
        sort_meta(install_dir + L"\\" + kMetaDir, kept, other);
        for (const std::wstring& path : kept)
        {
            warnings->push_back(to_utf8(path) +
                                " was kept, because it holds original files that an interrupted or"
                                " failed install replaced and could not put back");
        }
    }

    return Status::ok();
}

Status finish_uninstall(const std::wstring& install_dir)
{
    // This deletes from a process whose working directory is not the one that
    // asked for it.
    if (!is_full_path(install_dir))
    {
        return Status::error(Code::InvalidArgument,
                             "not a full path: \"" + to_utf8(install_dir) + "\"");
    }

    // The manifest is still here only when run_uninstall found a file in use.
    // Often that was the process that has exited since.
    InstallRecord record;
    if (record.load(install_dir))
    {
        for (const std::wstring& relative : record.files)
        {
            if (link_on_the_way(install_dir, relative).empty())
            {
                const std::wstring full = long_path(install_dir + L"\\" + relative);
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(full.c_str());
            }
        }
    }

    const std::wstring meta = install_dir + L"\\" + kMetaDir;
    std::vector<std::wstring> kept;
    std::vector<std::wstring> other;
    sort_meta(meta, kept, other);
    if (kept.empty())
    {
        remove_directory_tree(meta);
    }
    for (const std::wstring& path : other)
    {
        const DWORD attributes = GetFileAttributesW(long_path(path).c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES)
        {
            continue;
        }
        if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            remove_directory_tree(path);
            continue;
        }
        SetFileAttributesW(long_path(path).c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(long_path(path).c_str());
    }
    remove_recorded_directories(install_dir, record);

    // Asked first, because when the install directory is itself a link, removing
    // it succeeds with files still behind it.
    std::vector<std::wstring> left;
    if (!list_contents(install_dir, L"", {}, 0, left))
    {
        RemoveDirectoryW(long_path(install_dir).c_str());
    }
    return Status::ok();
}

} // namespace lwi::stub
