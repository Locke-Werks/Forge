#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "lwi/config.h"

namespace lwi::stub
{

/// The entries of InstallRecord::undo, each with its number taken off its keys.
std::vector<Config> undo_entries(const Config& undo);

/// The reverse, numbered from zero in the order given.
Config undo_from_entries(const std::vector<Config>& entries);

/// The undo state for the record of an update.
///
/// What an update finds in the registry is what the version before it wrote, so
/// what it captured as the state to restore is the product's own. The entries of
/// the previous record are the ones that lead back to before the first install.
/// They come first and unchanged, those included that the new version has no
/// action for. An entry of the update is added after them only when none of them
/// already undoes the same thing. Undoing runs backwards, so the oldest state is
/// the one that is left.
Config carry_over_undo(const Config& previous, const Config& current);

/// Registry content that belongs to the installed version, kept so that a failed
/// update can put it back after undoing itself.
///
/// The undo entries of associations only know how to delete, which is right for
/// an uninstall and would take the installed version's away here.
class RegistrySnapshot
{
  public:
    void add_tree(HKEY root, const std::wstring& key);
    void add_value(HKEY root, const std::wstring& key, const std::wstring& name);

    /// Writes everything back. Deletes nothing.
    void restore() const;

  private:
    struct Value
    {
        HKEY root;
        std::wstring key;
        std::wstring name;
        DWORD type;
        std::vector<uint8_t> data;
    };
    std::vector<Value> values_;
};

/// Adds what the undo entries of associations would delete.
void snapshot_associations(const Config& undo, RegistrySnapshot& snapshot);

} // namespace lwi::stub
