#include "undo.h"

#include <algorithm>
#include <charconv>
#include <map>
#include <string_view>

#include "lwi/win_file.h"

namespace lwi::stub
{
namespace
{

/// Compared the way the registry and the service database compare names.
bool same_text(const std::wstring& a, const std::wstring& b)
{
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(),
                                static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

bool same_field(const Config& a, const Config& b, std::string_view field)
{
    return same_text(to_wide(a.get(field)), to_wide(b.get(field)));
}

/// True when undoing older also undoes newer.
bool covers(const Config& older, const Config& newer)
{
    const std::string_view kind = older.get("kind");
    const std::string_view newer_kind = newer.get("kind");

    if (kind == "regtree")
    {
        // The whole key goes, so whatever the update wrote below it goes too.
        // Restoring a value there would bring back one the product wrote.
        if (newer_kind == "service" || !same_field(older, newer, "hive"))
        {
            return false;
        }
        const std::wstring tree = to_wide(older.get("key"));
        const std::wstring key = to_wide(newer.get("key"));
        return !tree.empty() && key.size() >= tree.size() &&
               same_text(key.substr(0, tree.size()), tree) &&
               (key.size() == tree.size() || key[tree.size()] == L'\\');
    }

    // The same value, once written as an association and now by an action.
    const bool same_kind = kind == newer_kind || (kind == "regvalue" && newer_kind == "registry");
    return same_kind && same_field(older, newer, "hive") && same_field(older, newer, "key") &&
           same_field(older, newer, "name") && same_field(older, newer, "entry");
}

HKEY root_of(const Config& entry)
{
    return entry.get("hive") == "HKLM" ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
}

} // namespace

std::vector<Config> undo_entries(const Config& undo)
{
    // Grouped from the keys that are there rather than counted up to the
    // recorded number, which comes from a file and may be anything.
    const int64_t count = undo.get_int("count", 0);
    std::map<int64_t, Config> numbered;
    for (const auto& [key, value] : undo.entries())
    {
        const size_t dot = key.find('.');
        if (dot == std::string::npos)
        {
            continue;
        }
        int64_t index = 0;
        const auto result = std::from_chars(key.data(), key.data() + dot, index);
        if (result.ec == std::errc{} && result.ptr == key.data() + dot && index >= 0 &&
            index < count)
        {
            numbered[index].set(key.substr(dot + 1), value);
        }
    }

    std::vector<Config> entries;
    for (auto& [index, entry] : numbered)
    {
        entries.push_back(std::move(entry));
    }
    return entries;
}

Config undo_from_entries(const std::vector<Config>& entries)
{
    Config undo;
    for (size_t i = 0; i < entries.size(); ++i)
    {
        for (const auto& [key, value] : entries[i].entries())
        {
            undo.set(std::to_string(i) + "." + key, value);
        }
    }
    undo.set("count", std::to_string(entries.size()));
    return undo;
}

Config carry_over_undo(const Config& previous, const Config& current)
{
    const std::vector<Config> older = undo_entries(previous);
    std::vector<Config> merged = older;
    for (Config& entry : undo_entries(current))
    {
        if (std::none_of(older.begin(), older.end(),
                         [&](const Config& known) { return covers(known, entry); }))
        {
            merged.push_back(std::move(entry));
        }
    }
    return undo_from_entries(merged);
}

void RegistrySnapshot::add_value(HKEY root, const std::wstring& key, const std::wstring& name)
{
    HKEY handle = nullptr;
    if (RegOpenKeyExW(root, key.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &handle) != ERROR_SUCCESS)
    {
        return;
    }
    DWORD type = 0;
    DWORD size = 0;
    if (RegQueryValueExW(handle, name.c_str(), nullptr, &type, nullptr, &size) == ERROR_SUCCESS)
    {
        std::vector<uint8_t> data(size);
        if (size == 0 || RegQueryValueExW(handle, name.c_str(), nullptr, &type, data.data(),
                                          &size) == ERROR_SUCCESS)
        {
            data.resize(size);
            values_.push_back({root, key, name, type, std::move(data)});
        }
    }
    RegCloseKey(handle);
}

void RegistrySnapshot::add_tree(HKEY root, const std::wstring& key)
{
    HKEY handle = nullptr;
    if (RegOpenKeyExW(root, key.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &handle) != ERROR_SUCCESS)
    {
        return;
    }

    DWORD longest_value = 0;
    DWORD longest_key = 0;
    RegQueryInfoKeyW(handle, nullptr, nullptr, nullptr, nullptr, &longest_key, nullptr, nullptr,
                     &longest_value, nullptr, nullptr, nullptr);

    std::wstring name(static_cast<size_t>(longest_value) + 1, L'\0');
    for (DWORD i = 0;; ++i)
    {
        DWORD length = static_cast<DWORD>(name.size());
        if (RegEnumValueW(handle, i, name.data(), &length, nullptr, nullptr, nullptr, nullptr) !=
            ERROR_SUCCESS)
        {
            break;
        }
        add_value(root, key, name.substr(0, length));
    }

    name.assign(static_cast<size_t>(longest_key) + 1, L'\0');
    for (DWORD i = 0;; ++i)
    {
        DWORD length = static_cast<DWORD>(name.size());
        if (RegEnumKeyExW(handle, i, name.data(), &length, nullptr, nullptr, nullptr, nullptr) !=
            ERROR_SUCCESS)
        {
            break;
        }
        add_tree(root, key + L"\\" + name.substr(0, length));
    }
    RegCloseKey(handle);
}

void RegistrySnapshot::restore() const
{
    for (const Value& value : values_)
    {
        HKEY handle = nullptr;
        if (RegCreateKeyExW(value.root, value.key.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
                            KEY_WRITE | KEY_WOW64_64KEY, nullptr, &handle,
                            nullptr) == ERROR_SUCCESS)
        {
            RegSetValueExW(handle, value.name.c_str(), 0, value.type, value.data.data(),
                           static_cast<DWORD>(value.data.size()));
            RegCloseKey(handle);
        }
    }
}

void snapshot_associations(const Config& undo, RegistrySnapshot& snapshot)
{
    for (const Config& entry : undo_entries(undo))
    {
        const std::wstring key = to_wide(entry.get("key"));
        if (key.empty())
        {
            continue;
        }
        if (entry.get("kind") == "regtree")
        {
            snapshot.add_tree(root_of(entry), key);
        }
        else if (entry.get("kind") == "regvalue")
        {
            snapshot.add_value(root_of(entry), key, to_wide(entry.get("name")));
        }
    }
}

} // namespace lwi::stub
