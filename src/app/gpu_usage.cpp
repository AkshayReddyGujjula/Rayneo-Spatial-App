#include "app/gpu_usage.h"

#include "app/engine_protocol.h"
#include "util/utf8_path.h"

#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cwchar>
#include <map>

namespace gt {
namespace {

std::wstring exe_name_of(uint32_t pid, std::wstring& full_path) {
    if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path[1024];
        DWORD size = static_cast<DWORD>(std::size(path));
        const bool ok = QueryFullProcessImageNameW(process, 0, path, &size) != FALSE;
        CloseHandle(process);
        if (ok) {
            full_path = path;
            return full_path.substr(full_path.find_last_of(L'\\') + 1);
        }
    }
    // Protected or another user's: the process list still has the file name.
    std::wstring name;
    HANDLE list = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (list == INVALID_HANDLE_VALUE) return name;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Process32FirstW(list, &entry); more; more = Process32NextW(list, &entry)) {
        if (entry.th32ProcessID == pid) {
            name = entry.szExeFile;
            break;
        }
    }
    CloseHandle(list);
    return name;
}

// The "File description" of a program, which Task Manager shows as its name.
std::wstring file_description(const std::wstring& path) {
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (size == 0) return {};
    std::vector<BYTE> data(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data())) return {};
    struct Language {
        WORD language;
        WORD code_page;
    };
    Language* languages = nullptr;
    UINT bytes = 0;
    if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&languages), &bytes) ||
        bytes < sizeof(Language)) {
        return {};
    }
    wchar_t key[64];
    std::swprintf(key, std::size(key), L"\\StringFileInfo\\%04x%04x\\FileDescription", languages->language,
                  languages->code_page);
    wchar_t* text = nullptr;
    UINT length = 0;
    if (!VerQueryValueW(data.data(), key, reinterpret_cast<void**>(&text), &length) || length == 0) return {};
    std::wstring name(text, wcsnlen(text, length));
    const size_t first = name.find_first_not_of(L" \t");
    if (first == std::wstring::npos) return {};
    name = name.substr(first, name.find_last_not_of(L" \t") - first + 1);
    if (name.size() > 60) name.resize(60);
    return name;
}

}  // namespace

bool parse_gpu_engine_instance(const std::wstring& instance, GpuEngineUse& use) {
    unsigned pid = 0;
    unsigned high = 0;
    unsigned low = 0;
    if (swscanf_s(instance.c_str(), L"pid_%u_luid_0x%x_0x%x_", &pid, &high, &low) != 3) return false;
    use.pid = pid;
    use.adapter = (static_cast<uint64_t>(high) << 32) | low;
    const std::wstring marker = L"_engtype_";
    const size_t at = instance.find(marker);
    use.engine = at == std::wstring::npos ? std::wstring() : instance.substr(at + marker.size());
    return true;
}

bool never_blamed_for_gpu(const std::wstring& exe_name) {
    static const wchar_t* const kNames[] = {kEngineExecutableName, kAppExecutableName, kCalibrationExecutableName,
                                            L"dwm.exe", L"csrss.exe", L"System"};
    return std::any_of(std::begin(kNames), std::end(kNames),
                       [&](const wchar_t* name) { return _wcsicmp(name, exe_name.c_str()) == 0; });
}

GpuUser pick_gpu_user(const std::vector<GpuEngineUse>& uses, uint64_t adapter,
                      const std::function<ProcessName(uint32_t)>& name_of) {
    std::map<uint32_t, double> busiest;
    for (const GpuEngineUse& use : uses) {
        if ((adapter != 0 && use.adapter != adapter) || use.engine.rfind(L"Video", 0) == 0) continue;
        double& percent = busiest[use.pid];
        percent = std::max(percent, use.percent);
    }
    std::vector<std::pair<double, uint32_t>> order;
    for (const auto& [pid, percent] : busiest) {
        if (percent >= kGpuUserMinPercent) order.emplace_back(percent, pid);
    }
    std::sort(order.rbegin(), order.rend());
    for (const auto& [percent, pid] : order) {
        const ProcessName name = name_of(pid);
        if (name.exe.empty() || never_blamed_for_gpu(name.exe)) continue;
        std::wstring shown = name.friendly;
        if (shown.empty()) {
            shown = name.exe.substr(0, name.exe.find_last_of(L'.'));
        }
        GpuUser user;
        user.name = utf8_from_path(std::filesystem::path(shown));
        user.exe = utf8_from_path(std::filesystem::path(name.exe));
        user.percent = static_cast<int>(std::min(percent, 100.0) + 0.5);
        return user;
    }
    return {};
}

ProcessName process_name(uint32_t pid) {
    ProcessName name;
    std::wstring path;
    name.exe = exe_name_of(pid, path);
    if (!path.empty()) name.friendly = file_description(path);
    return name;
}

bool GpuUsageReader::begin() {
    if (query_ == nullptr) {
        PDH_HQUERY query = nullptr;
        PDH_HCOUNTER counter = nullptr;
        if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) return false;
        if (PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &counter) != ERROR_SUCCESS) {
            PdhCloseQuery(query);
            return false;
        }
        query_ = query;
        counter_ = counter;
    }
    if (PdhCollectQueryData(query_) != ERROR_SUCCESS) {
        close();
        return false;
    }
    return true;
}

std::vector<GpuEngineUse> GpuUsageReader::finish() {
    std::vector<GpuEngineUse> uses;
    if (query_ == nullptr || PdhCollectQueryData(query_) != ERROR_SUCCESS) return uses;
    DWORD bytes = 0;
    DWORD count = 0;
    if (PdhGetFormattedCounterArrayW(counter_, PDH_FMT_DOUBLE, &bytes, &count, nullptr) !=
        static_cast<PDH_STATUS>(PDH_MORE_DATA)) {
        return uses;
    }
    std::vector<BYTE> buffer(bytes);
    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
    if (PdhGetFormattedCounterArrayW(counter_, PDH_FMT_DOUBLE, &bytes, &count, items) != ERROR_SUCCESS) return uses;
    for (DWORD i = 0; i < count; ++i) {
        const PDH_FMT_COUNTERVALUE& value = items[i].FmtValue;
        GpuEngineUse use;
        if ((value.CStatus == PDH_CSTATUS_VALID_DATA || value.CStatus == PDH_CSTATUS_NEW_DATA) &&
            value.doubleValue > 0.0 && parse_gpu_engine_instance(items[i].szName, use)) {
            use.percent = value.doubleValue;
            uses.push_back(std::move(use));
        }
    }
    return uses;
}

void GpuUsageReader::close() {
    if (query_ != nullptr) PdhCloseQuery(query_);
    query_ = nullptr;
    counter_ = nullptr;
}

}  // namespace gt
