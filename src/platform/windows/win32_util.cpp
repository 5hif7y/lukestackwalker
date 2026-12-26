#include "platform/windows/win32_util.hpp"
#include "platform/sampler_backend.hpp"
#include <algorithm>
#include <tlhelp32.h>

namespace lukesw {

std::wstring to_wide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

std::string to_utf8(const wchar_t* wide, int length) {
    if (!wide) return {};
    if (length < 0) length = static_cast<int>(wcslen(wide));
    if (length == 0) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, wide, length, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, length, out.data(), n, nullptr, nullptr);
    return out;
}

std::string error_text(DWORD code) {
    wchar_t text[512];
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                             text, static_cast<DWORD>(std::size(text)), nullptr);
    while (n > 0 && (text[n - 1] == L'\r' || text[n - 1] == L'\n' || text[n - 1] == L' ' || text[n - 1] == L'.')) --n;
    return to_utf8(text, static_cast<int>(n)) + " (" + std::to_string(code) + ")";
}

std::vector<ProcessEntry> enumerate_processes() {
    std::vector<ProcessEntry> out;
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot) return out;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Process32FirstW(snapshot.get(), &entry); more; more = Process32NextW(snapshot.get(), &entry)) {
        ProcessEntry process;
        process.pid = entry.th32ProcessID;
        process.name = to_utf8(entry.szExeFile);
        Handle opened(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID));
        if (opened) {
            wchar_t path[MAX_PATH * 4];
            DWORD length = static_cast<DWORD>(std::size(path));
            if (QueryFullProcessImageNameW(opened.get(), 0, path, &length)) process.cmdline = to_utf8(path, static_cast<int>(length));
        }
        // What the sampler needs; another user's programs refuse it.
        Handle readable(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, entry.th32ProcessID));
        process.owned_by_current_user = static_cast<bool>(readable);
        out.push_back(std::move(process));
    }
    std::sort(out.begin(), out.end(), [](const ProcessEntry& a, const ProcessEntry& b) { return a.pid < b.pid; });
    return out;
}

} // namespace lukesw
