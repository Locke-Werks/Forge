#include "folders.h"

#include <objbase.h>

#include <cwchar>
#include <cwctype>

#include "lwi/win_file.h"

namespace lwi::stub
{
namespace
{

FolderLookup g_lookup = &SHGetKnownFolderPath;

std::wstring look_up(REFKNOWNFOLDERID id, DWORD flags, HANDLE token)
{
    PWSTR path = nullptr;
    std::wstring out;
    if (SUCCEEDED(g_lookup(id, flags, token, &path)) && path != nullptr)
    {
        out = path;
    }
    // Documented as the caller's to free whether or not the call succeeded.
    CoTaskMemFree(path);
    return out;
}

} // namespace

FolderLookup set_folder_lookup(FolderLookup lookup)
{
    const FolderLookup previous = g_lookup;
    g_lookup = lookup != nullptr ? lookup : &SHGetKnownFolderPath;
    return previous;
}

std::wstring known_folder(REFKNOWNFOLDERID id, HANDLE token)
{
    return look_up(id, KF_FLAG_DONT_VERIFY, token);
}

std::wstring create_known_folder(REFKNOWNFOLDERID id)
{
    return look_up(id, KF_FLAG_CREATE, nullptr);
}

bool is_full_path(const std::wstring& path)
{
    std::wstring p = path;
    if (p.compare(0, 8, L"\\\\?\\UNC\\") == 0)
    {
        p = L"\\\\" + p.substr(8);
    }
    else if (p.compare(0, 4, L"\\\\?\\") == 0)
    {
        p = p.substr(4);
    }
    p = normalize_path(p);

    if (p.size() >= 3 && iswalpha(p[0]) != 0 && p[1] == L':' && p[2] == L'\\')
    {
        return true;
    }
    if (p.size() < 3 || p[0] != L'\\' || p[1] != L'\\')
    {
        return false;
    }
    const size_t share = p.find(L'\\', 2);
    if (share == std::wstring::npos || share == 2 || share + 1 >= p.size())
    {
        return false;
    }
    const std::wstring server = p.substr(2, share - 2);
    return server != L"." && server != L"?" && p[share + 1] != L'\\';
}

Status expand_install_dir(const std::wstring& input, std::wstring& out)
{
    struct Token
    {
        const wchar_t* name;
        const KNOWNFOLDERID* id;
    };
    static const Token tokens[] = {
        {L"{ProgramFiles}", &FOLDERID_ProgramFilesX64},
        {L"{ProgramData}", &FOLDERID_ProgramData},
        {L"{LocalAppData}", &FOLDERID_LocalAppData},
        {L"{LocalPrograms}", &FOLDERID_UserProgramFiles},
        {L"{Desktop}", &FOLDERID_Desktop},
    };

    out = input;
    for (const Token& token : tokens)
    {
        const size_t pos = out.find(token.name);
        if (pos != std::wstring::npos)
        {
            const std::wstring folder = known_folder(*token.id);
            if (folder.empty())
            {
                out.clear();
                return Status::error(Code::IoError,
                                     "Windows could not say where " + to_utf8(token.name) +
                                         " is for this account, so there is no folder to "
                                         "install to. Nothing was changed.");
            }
            out.replace(pos, wcslen(token.name), folder);
        }
    }
    return Status::ok();
}

Status choose_install_dir(const std::wstring& command_line, const std::wstring& configured,
                          const std::wstring& product, std::wstring& out)
{
    out = command_line;
    if (out.empty())
    {
        const std::wstring source =
            configured.empty() ? L"{ProgramFiles}\\" + product : configured;
        if (Status s = expand_install_dir(source, out); !s)
        {
            return s;
        }
    }
    if (!is_full_path(out))
    {
        const std::string refused = to_utf8(out);
        out.clear();
        return Status::error(Code::InvalidArgument,
                             "The install directory \"" + refused +
                                 "\" is not a full path. It has to start with a drive or a "
                                 "\\\\server\\share. Nothing was changed.");
    }
    return Status::ok();
}

} // namespace lwi::stub
