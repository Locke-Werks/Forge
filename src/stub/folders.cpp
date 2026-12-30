#include "folders.h"

#include <objbase.h>

#include <cwchar>

namespace lwi::stub
{
namespace
{

FolderLookup g_lookup = &SHGetKnownFolderPath;

} // namespace

FolderLookup set_folder_lookup(FolderLookup lookup)
{
    const FolderLookup previous = g_lookup;
    g_lookup = lookup != nullptr ? lookup : &SHGetKnownFolderPath;
    return previous;
}

std::wstring known_folder(REFKNOWNFOLDERID id, HANDLE token)
{
    PWSTR path = nullptr;
    if (FAILED(g_lookup(id, KF_FLAG_DEFAULT, token, &path)))
    {
        return {};
    }
    std::wstring out(path);
    CoTaskMemFree(path);
    return out;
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
            out.replace(pos, wcslen(token.name), known_folder(*token.id));
        }
    }
    return Status::ok();
}

} // namespace lwi::stub
