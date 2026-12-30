#pragma once

#include <windows.h>

#include <shlobj.h>

#include <string>

#include "lwi/error.h"

namespace lwi::stub
{

/// The signature of SHGetKnownFolderPath, so a test can stand in for it.
using FolderLookup = HRESULT(STDAPICALLTYPE*)(REFKNOWNFOLDERID id, DWORD flags, HANDLE token,
                                              PWSTR* path);

/// Replaces the shell lookup and returns the one it replaced. Null restores the
/// real one.
///
/// For tests only. The state that matters here is a profile that is missing a
/// folder, and producing that for real means deleting it from somebody's
/// profile.
FolderLookup set_folder_lookup(FolderLookup lookup);

/// A known folder resolved against a specific user's token, or the current one
/// when token is null. Empty when it cannot be resolved.
///
/// SHGetKnownFolderPath takes a token for exactly this reason. Reading
/// %LOCALAPPDATA% out of the environment instead returns whatever the elevated
/// process inherited, which is the wrong profile in the case that matters.
std::wstring known_folder(REFKNOWNFOLDERID id, HANDLE token = nullptr);

/// Expands the tokens allowed in install.dir.
///
/// Resolved through SHGetKnownFolderPath rather than by reading environment
/// variables, because %ProgramFiles% is rewritten by WOW64 and an environment
/// block is inherited from whoever launched the process.
Status expand_install_dir(const std::wstring& input, std::wstring& out);

} // namespace lwi::stub
