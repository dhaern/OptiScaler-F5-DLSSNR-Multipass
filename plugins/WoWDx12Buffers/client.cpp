#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "client.h"
#include <bcrypt.h>
#include <psapi.h>
#include <charconv>
#include <cstring>
#include <memory>
#include <string_view>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace
{
using Text = std::string_view;

// Read the entire sidecar next to the loaded ASI. An oversized file must never be treated as a valid prefix.
template <size_t N> Text ReadFileBesideAsi(const wchar_t* name, char (&data)[N], bool* missing = nullptr)
{
    wchar_t file[MAX_PATH] {};
    const DWORD n = GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), file, MAX_PATH);
    auto* slash = wcsrchr(file, L'\\');
    if (!n || n >= MAX_PATH || !slash || slash - file + 1 + wcslen(name) >= MAX_PATH)
        return {};
    wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - file), name);
    HANDLE f = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE)
    {
        if (missing)
            *missing = GetLastError() == ERROR_FILE_NOT_FOUND;
        return {};
    }
    DWORD got = 0;
    LARGE_INTEGER size {};
    const bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart <= N &&
                    ReadFile(f, data, DWORD(N), &got, nullptr) && got == size.QuadPart;
    CloseHandle(f);
    return ok ? Text(data, got) : Text {};
}

Text Take(Text& text, char delimiter)
{
    const auto part = text.substr(0, text.find(delimiter));
    text.remove_prefix(part.size() + (part.size() < text.size()));
    return part;
}

bool Number(Text field, DWORD& value, int base = 10)
{
    if (field.empty() || (field.size() > 1 && field.front() == '0'))
        return false;
    const auto end = field.data() + field.size();
    const auto parsed = std::from_chars(field.data(), end, value, base);
    return parsed.ec == std::errc {} && parsed.ptr == end;
}

bool Version(Text text)
{
    DWORD n;
    for (int i = 0; i < 3; ++i)
        if (!Number(Take(text, '.'), n))
            return false;
    return Number(text, n);
}

bool FileVersion(const wchar_t* file, Client& client)
{
    // The client's build number does not fit in the 16-bit fields of VS_FIXEDFILEINFO.
    const DWORD bytes = GetFileVersionInfoSizeW(file, nullptr);
    if (!bytes || bytes > 1024 * 1024)
        return false;
    std::unique_ptr<BYTE[]> data(new (std::nothrow) BYTE[bytes]);
    WORD* translation = nullptr;
    UINT size = 0;
    if (!data || !GetFileVersionInfoW(file, 0, bytes, data.get()) ||
        !VerQueryValueW(data.get(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translation), &size) ||
        size < 2 * sizeof(WORD))
        return false;
    wchar_t query[64];
    swprintf_s(query, L"\\StringFileInfo\\%04x%04x\\FileVersion", translation[0], translation[1]);
    wchar_t* version = nullptr;
    if (!VerQueryValueW(data.get(), query, reinterpret_cast<void**>(&version), &size) || !size ||
        size > sizeof(client.version) || version[size - 1] || wcsnlen(version, size) != size - 1)
        return false;
    return WideCharToMultiByte(CP_UTF8, 0, version, int(size), client.version, sizeof(client.version), nullptr,
                               nullptr) &&
           Version(client.version);
}

// Page protection at startup need not describe the caller when it runs. Use the hashed file's section table.
bool ExecutableRva(const BYTE* file, const Client& client, DWORD rva)
{
    IMAGE_DOS_HEADER dos;
    if (client.bytes < sizeof(dos))
        return false;
    std::memcpy(&dos, file, sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < LONG(sizeof(dos)))
        return false;

    size_t offset = size_t(dos.e_lfanew);
    IMAGE_NT_HEADERS64 pe;
    if (offset > client.bytes || sizeof(pe) > client.bytes - offset)
        return false;
    std::memcpy(&pe, file + offset, sizeof(pe));
    offset += sizeof(pe);
    const auto& header = pe.FileHeader;
    const auto& opt = pe.OptionalHeader;
    if (pe.Signature != IMAGE_NT_SIGNATURE || header.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        header.SizeOfOptionalHeader != sizeof(opt) || opt.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        opt.SizeOfImage != client.image || opt.SizeOfHeaders > client.bytes || offset > opt.SizeOfHeaders ||
        header.NumberOfSections > (opt.SizeOfHeaders - offset) / sizeof(IMAGE_SECTION_HEADER))
        return false;

    DWORD end = opt.SizeOfHeaders;
    bool executable = false;
    for (UINT i = 0; i < header.NumberOfSections; ++i)
    {
        IMAGE_SECTION_HEADER section;
        std::memcpy(&section, file + offset, sizeof(section));
        offset += sizeof(section);
        const auto start = section.VirtualAddress, size = section.Misc.VirtualSize;
        if (start < end || start >= client.image || !size || size > client.image - start)
            return false;
        end = start + size;
        if (start <= rva && rva < end)
            executable = (section.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
    }
    return executable;
}

const char* Profiles(Client& client, const BYTE* file)
{
    char data[16384];
    Text input = ReadFileBesideAsi(L"WoWDx12Buffers.profiles", data);
    if (input.empty())
        return "profiles-missing-empty-or-oversize";
    struct Row
    {
        Text version, sha;
    } seen[128];
    UINT count = 0;
    DWORD matched = 0;
    while (!input.empty())
    {
        auto row = Take(input, '\n');
        if (row.ends_with('\r'))
            row.remove_suffix(1);
        if (row.empty() || row.size() > 144 || count == _countof(seen))
            return "profiles-row-limit";
        const auto version = Take(row, ' ');
        DWORD bytes, image, rva;
        if (!Version(version) || !Number(Take(row, ' '), bytes) || !bytes || !Number(Take(row, ' '), image) || !image)
            return "profiles-invalid-version-or-size";
        const auto sha = Take(row, ' ');
        if (sha.size() != 64 || sha.find_first_not_of("0123456789ABCDEF") != Text::npos || !row.starts_with("0x") ||
            !Number(row.substr(2), rva, 16) || !rva || rva >= image)
            return "profiles-invalid-sha-or-rva";
        for (UINT i = 0; i < count; ++i)
            if (version == seen[i].version || sha == seen[i].sha)
                return "profiles-ambiguous";
        seen[count++] = { version, sha };
        if (sha != client.sha)
            continue;
        if (version != client.version || client.bytes != bytes || client.image != image)
            return "profile-image-mismatch";
        if (!ExecutableRva(file, client, rva))
            return "profile-not-executable";
        matched = rva;
    }
    client.rva = matched;
    return nullptr;
}
} // namespace

const char* CheckExperimentalAMD()
{
    char data[128];
    bool missing = false;
    auto ini = ReadFileBesideAsi(L"WoWDx12Buffers.ini", data, &missing);
    if (ini.empty())
        return missing ? "experimental-amd-ini-missing" : "experimental-amd-ini-unreadable-or-invalid";
    if (ini.starts_with("\xEF\xBB\xBF"))
        ini.remove_prefix(3);
    auto trim = [](Text s)
    {
        const auto first = s.find_first_not_of(" \t");
        return first == Text::npos ? Text {} : s.substr(first, s.find_last_not_of(" \t") - first + 1);
    };
    bool section = false;
    Text value;
    while (!ini.empty())
    {
        auto line = Take(ini, '\n');
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        line = trim(line);
        if (line.empty())
            continue;
        if (!section && line == "[Experimental]")
            section = true;
        else if (section && value.empty() && trim(Take(line, '=')) == "DedicatedAMD" && !trim(line).empty())
            value = trim(line);
        else
            return "experimental-amd-ini-invalid";
    }
    if (value == "0")
        return "experimental-amd-disabled";
    return value == "1" ? nullptr : "experimental-amd-ini-invalid";
}

const char* ReadClient(Client& client)
{
    MODULEINFO m {};
    wchar_t file[MAX_PATH] {};
    const DWORD n = GetModuleFileNameW(nullptr, file, MAX_PATH);
    const auto* name = wcsrchr(file, L'\\');
    if (!n || n >= MAX_PATH || !name || _wcsicmp(name + 1, L"Wow.exe") ||
        !GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &m, sizeof(m)) || !m.lpBaseOfDll ||
        !m.SizeOfImage || UINT_PTR(m.lpBaseOfDll) > UINTPTR_MAX - m.SizeOfImage)
        return "unsupported-main-image";
    client.base = UINT_PTR(m.lpBaseOfDll);
    client.image = m.SizeOfImage;
    HANDLE f = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return "client-open";
    LARGE_INTEGER length {};
    const bool valid =
        GetFileSizeEx(f, &length) && length.QuadPart > 0 && !length.HighPart && FileVersion(file, client);
    HANDLE map = valid ? CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
    CloseHandle(f);
    if (!map)
        return "client-size-version-or-map";
    client.bytes = length.LowPart;
    std::unique_ptr<BYTE, decltype(&UnmapViewOfFile)> bytes(
        static_cast<BYTE*>(MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0)), UnmapViewOfFile);
    CloseHandle(map);
    if (!bytes)
        return "client-view";
    BYTE digest[32];
    const auto status =
        BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, bytes.get(), client.bytes, digest, sizeof(digest));
    if (status != 0)
        return "client-hash";
    constexpr char hex[] = "0123456789ABCDEF";
    for (UINT i = 0; i < sizeof(digest); ++i)
    {
        client.sha[i * 2] = hex[digest[i] >> 4];
        client.sha[i * 2 + 1] = hex[digest[i] & 15];
    }
    return Profiles(client, bytes.get());
}
