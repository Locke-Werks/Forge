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
/// when token is null. Empty when it cannot be resolved, which a caller must
/// treat as a failure and never join onto.
///
/// The folder does not have to exist, and asking does not create it. A new
/// Windows account has no %LOCALAPPDATA%\Programs until something puts it there,
/// and by default the shell reports that as a failure to resolve.
///
/// SHGetKnownFolderPath takes a token for exactly this reason. Reading
/// %LOCALAPPDATA% out of the environment instead returns whatever the elevated
/// process inherited, which is the wrong profile in the case that matters.
std::wstring known_folder(REFKNOWNFOLDERID id, HANDLE token = nullptr);

/// The same folder for the current token, created if it is missing. For a caller
/// about to write into it.
std::wstring create_known_folder(REFKNOWNFOLDERID id);

/// True for a path that names its own drive or \\server\share.
///
/// Anything else is resolved against whatever directory the process happens to
/// be in, so it means one folder to the installer and another to whoever reads
/// the uninstall entry later.
bool is_full_path(const std::wstring& path);

/// Expands the tokens allowed in install.dir.
///
/// Fails, naming the token, when one cannot be resolved. An empty string in its
/// place would turn "{LocalPrograms}\Thing" into the root of the drive.
///
/// Resolved through SHGetKnownFolderPath rather than by reading environment
/// variables, because %ProgramFiles% is rewritten by WOW64 and an environment
/// block is inherited from whoever launched the process.
Status expand_install_dir(const std::wstring& input, std::wstring& out);

/// Decides where to install: the command line's directory if there is one, then
/// install.dir, then Program Files. Fails rather than return a path that is not
/// a full one.
Status choose_install_dir(const std::wstring& command_line, const std::wstring& configured,
                          const std::wstring& product, std::wstring& out);

} // namespace lwi::stub
