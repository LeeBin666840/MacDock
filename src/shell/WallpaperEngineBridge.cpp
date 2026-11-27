#include "pch.h"

#include "core/Log.h"
#include "core/StringUtil.h"
#include "shell/WallpaperEngineBridge.h"

namespace {

using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValueType;

std::wstring ToLowerCopy(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& ch : out) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return out;
}

std::wstring NormalizePathSlashes(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& ch : out) {
        if (ch == L'/') ch = L'\\';
    }
    while (out.size() > 3 && out.back() == L'\\') {
        out.pop_back();
    }
    return out;
}

bool FileExists(const std::wstring& path) {
    if (path.empty()) return false;
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool DirectoryExists(const std::wstring& path) {
    if (path.empty()) return false;
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::string ReadFileUtf8(const std::filesystem::path& p, size_t maxBytes = 512 * 1024) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(p, ec);
    if (ec || sz == 0 || sz > maxBytes) return {};
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return {};
    std::string raw(static_cast<size_t>(sz), '\0');
    ifs.read(raw.data(), static_cast<std::streamsize>(raw.size()));
    raw.resize(static_cast<size_t>(ifs.gcount()));
    return raw;
}

std::wstring ReadRegistryString(HKEY root, const wchar_t* subKey, const wchar_t* valueName) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &key) != ERROR_SUCCESS || !key) return {};
    wchar_t buf[1024]{};
    DWORD cb = sizeof(buf);
    DWORD type = 0;
    std::wstring res;
    if (RegQueryValueExW(key, valueName, nullptr, &type, reinterpret_cast<BYTE*>(buf), &cb) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        res = buf;
    }
    RegCloseKey(key);
    return res;
}

std::wstring ExtractBasenameLower(std::wstring_view fullPath) {
    const size_t pos = fullPath.find_last_of(L"\\/");
    const std::wstring_view base = (pos == std::wstring_view::npos) ? fullPath : fullPath.substr(pos + 1);
    return ToLowerCopy(base);
}

std::wstring TryReadActiveWallpaperFromConfig(const std::wstring& exePath) {
    if (exePath.empty()) return {};
    std::error_code ec;
    const std::filesystem::path cfgPath = std::filesystem::path(exePath).parent_path() / L"config.json";
    if (!std::filesystem::exists(cfgPath, ec)) return {};

    std::string raw = ReadFileUtf8(cfgPath, 2 * 1024 * 1024);
    if (raw.empty()) return {};
    if (raw.size() >= 3 && static_cast<uint8_t>(raw[0]) == 0xEF &&
        static_cast<uint8_t>(raw[1]) == 0xBB && static_cast<uint8_t>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
    }

    // 在 config.json 中检索第一个包含 "project.json" 的选中壁纸路径
    const std::wstring wide = Str::FromUtf8(raw);
    const size_t marker = wide.find(L"project.json");
    if (marker == std::wstring::npos) return {};

    size_t start = wide.rfind(L'"', marker);
    size_t end = wide.find(L'"', marker);
    if (start == std::wstring::npos || end == std::wstring::npos || end <= start + 1) return {};

    std::wstring candidate = wide.substr(start + 1, end - start - 1);
    // 处理 JSON 转义反斜杠
    std::wstring unescaped;
    unescaped.reserve(candidate.size());
    for (size_t i = 0; i < candidate.size(); ++i) {
        if (candidate[i] == L'\\' && i + 1 < candidate.size() && candidate[i + 1] == L'\\') {
            unescaped.push_back(L'\\');
            ++i;
        } else {
            unescaped.push_back(candidate[i]);
        }
    }
    return NormalizePathSlashes(unescaped);
}

}  // namespace

WallpaperEngineBridge::WallpaperEngineBridge() : m_state(std::make_shared<SharedState>()) {}

WallpaperEngineBridge::~WallpaperEngineBridge() {
    if (m_state) m_state->shuttingDown.store(true);
}

bool WallpaperEngineBridge::IsWallpaperEngineProcessName(std::wstring_view exeNameLower) {
    const std::wstring base = ExtractBasenameLower(exeNameLower);
    return base == L"wallpaper32.exe" || base == L"wallpaper64.exe" ||
           base == L"webwallpaper32.exe" || base == L"webwallpaper64.exe";
}

bool WallpaperEngineBridge::IsWallpaperEngineWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;

    wchar_t cls[96]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) > 0) {
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) return true;
        if (wcsncmp(cls, L"WPE_", 4) == 0) return true;
    }

    // 检查父窗口或祖先窗口是否挂载在 Progman / WorkerW 桌面壁纸层下
    for (HWND parent = GetParent(hwnd); parent != nullptr; parent = GetParent(parent)) {
        wchar_t pcls[64]{};
        if (GetClassNameW(parent, pcls, ARRAYSIZE(pcls)) > 0) {
            if (wcscmp(pcls, L"Progman") == 0 || wcscmp(pcls, L"WorkerW") == 0) {
                return true;
            }
        }
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return false;

    bool isWeProc = false;
    if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t exeBuf[MAX_PATH * 2]{};
        DWORD len = ARRAYSIZE(exeBuf);
        if (QueryFullProcessImageNameW(hp, 0, exeBuf, &len) && len > 0) {
            isWeProc = IsWallpaperEngineProcessName(std::wstring_view(exeBuf, len));
        }
        CloseHandle(hp);
    }
    return isWeProc;
}

std::vector<std::wstring> WallpaperEngineBridge::ParseSteamLibraryFoldersVdf(const std::string& vdfUtf8) {
    std::vector<std::wstring> paths;
    const std::wstring text = Str::FromUtf8(vdfUtf8);
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t keyPos = text.find(L"\"path\"", pos);
        if (keyPos == std::wstring::npos) break;
        const size_t valStart = text.find(L'"', keyPos + 6);
        if (valStart == std::wstring::npos) break;
        size_t i = valStart + 1;
        std::wstring rawPath;
        while (i < text.size()) {
            if (text[i] == L'\\' && i + 1 < text.size()) {
                const wchar_t next = text[i + 1];
                if (next == L'\\' || next == L'"') {
                    rawPath.push_back(next);
                    i += 2;
                    continue;
                }
            }
            if (text[i] == L'"') {
                ++i;
                break;
            }
            rawPath.push_back(text[i]);
            ++i;
        }
        pos = i;
        std::wstring norm = NormalizePathSlashes(rawPath);
        if (!norm.empty()) {
            bool dup = false;
            for (const auto& existing : paths) {
                if (_wcsicmp(existing.c_str(), norm.c_str()) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) paths.push_back(std::move(norm));
        }
    }
    return paths;
}

std::optional<WallpaperEngineItem> WallpaperEngineBridge::ParseProjectJsonContent(
    const std::string& jsonUtf8, const std::wstring& dirPath, bool isBuiltin) {
    if (jsonUtf8.empty() || dirPath.empty()) return std::nullopt;

    std::string cleaned = jsonUtf8;
    if (cleaned.size() >= 3 && static_cast<uint8_t>(cleaned[0]) == 0xEF &&
        static_cast<uint8_t>(cleaned[1]) == 0xBB && static_cast<uint8_t>(cleaned[2]) == 0xBF) {
        cleaned.erase(0, 3);
    }

    JsonObject root{nullptr};
    if (!JsonObject::TryParse(Str::FromUtf8(cleaned), root) || !root) {
        return std::nullopt;
    }

    const std::wstring normDir = NormalizePathSlashes(dirPath);
    const std::filesystem::path fsDir(normDir);
    const std::wstring folderId = fsDir.filename().wstring();

    WallpaperEngineItem item;
    item.id = folderId;
    item.isBuiltin = isBuiltin;
    item.projectJsonPath = normDir + L"\\project.json";

    if (root.HasKey(L"title")) {
        const auto v = root.Lookup(L"title");
        if (v.ValueType() == JsonValueType::String) {
            item.title = std::wstring(v.GetString());
        }
    }
    if (item.title.empty()) {
        item.title = folderId.empty() ? L"未命名动态壁纸" : folderId;
    }

    if (root.HasKey(L"type")) {
        const auto v = root.Lookup(L"type");
        if (v.ValueType() == JsonValueType::String) {
            item.type = ToLowerCopy(std::wstring(v.GetString()));
        }
    }
    if (item.type.empty()) {
        item.type = L"scene";
    }

    if (root.HasKey(L"preview")) {
        const auto v = root.Lookup(L"preview");
        if (v.ValueType() == JsonValueType::String) {
            const std::wstring rel(v.GetString());
            if (!rel.empty()) {
                item.previewPath = normDir + L"\\" + NormalizePathSlashes(rel);
            }
        }
    }
    return item;
}

std::wstring WallpaperEngineBridge::BuildControlArguments(const std::wstring& command,
                                                          const std::wstring& filePath,
                                                          int monitorIndex) {
    std::wstring args = L"-control " + command;
    if (!filePath.empty()) {
        args += L" -file \"" + NormalizePathSlashes(filePath) + L"\"";
    }
    if (monitorIndex >= 0) {
        args += L" -monitor " + std::to_wstring(monitorIndex);
    }
    return args;
}

std::wstring WallpaperEngineBridge::FriendlyTypeLabel(const std::wstring& type) {
    const std::wstring lower = ToLowerCopy(type);
    if (lower == L"scene") return L"3D场景";
    if (lower == L"video") return L"视频";
    if (lower == L"web") return L"网页交互";
    if (lower == L"application") return L"互动应用";
    return L"动态";
}

bool WallpaperEngineBridge::IsEngineProcessRunning(std::wstring* outRunningExePath) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;

    bool found = false;
    PROCESSENTRY32W pe{sizeof(pe)};
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"wallpaper64.exe") == 0 ||
                _wcsicmp(pe.szExeFile, L"wallpaper32.exe") == 0) {
                found = true;
                if (outRunningExePath) {
                    if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
                        wchar_t buf[MAX_PATH * 2]{};
                        DWORD len = ARRAYSIZE(buf);
                        if (QueryFullProcessImageNameW(hp, 0, buf, &len) && len > 0) {
                            outRunningExePath->assign(buf, len);
                        }
                        CloseHandle(hp);
                    }
                }
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

std::vector<std::wstring> WallpaperEngineBridge::DetectSteamLibraries() {
    std::vector<std::wstring> libs;
    auto addLib = [&](const std::wstring& p) {
        if (p.empty()) return;
        const std::wstring norm = NormalizePathSlashes(p);
        for (const auto& e : libs) {
            if (_wcsicmp(e.c_str(), norm.c_str()) == 0) return;
        }
        libs.push_back(norm);
    };

    const std::wstring s1 = ReadRegistryString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
    const std::wstring s2 =
        ReadRegistryString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath");
    const std::wstring s3 = ReadRegistryString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath");

    for (const auto& root : {s1, s2, s3}) {
        if (root.empty()) continue;
        const std::wstring normRoot = NormalizePathSlashes(root);
        addLib(normRoot);
        const std::wstring vdfPath = normRoot + L"\\steamapps\\libraryfolders.vdf";
        if (FileExists(vdfPath)) {
            const std::string vdfRaw = ReadFileUtf8(std::filesystem::path(vdfPath));
            for (const auto& parsed : ParseSteamLibraryFoldersVdf(vdfRaw)) {
                addLib(parsed);
            }
        }
    }

    for (wchar_t drive = L'C'; drive <= L'G'; ++drive) {
        const std::wstring prefix = std::wstring(1, drive) + L":\\";
        for (const wchar_t* rel : {L"SteamLibrary", L"Steam", L"Program Files (x86)\\Steam", L"Program Files\\Steam",
                                   L"Games\\Steam", L"Games\\SteamLibrary"}) {
            const std::wstring cand = prefix + rel;
            if (DirectoryExists(cand + L"\\steamapps")) {
                addLib(cand);
            }
        }
    }
    return libs;
}

std::wstring WallpaperEngineBridge::DetectExePath(const std::wstring& customExePath, bool& outRunning) {
    std::wstring runningPath;
    outRunning = IsEngineProcessRunning(&runningPath);

    if (!customExePath.empty()) {
        const std::wstring expanded = NormalizePathSlashes(Str::ExpandEnv(customExePath));
        if (FileExists(expanded)) return expanded;
        if (DirectoryExists(expanded)) {
            if (FileExists(expanded + L"\\wallpaper64.exe")) return expanded + L"\\wallpaper64.exe";
            if (FileExists(expanded + L"\\wallpaper32.exe")) return expanded + L"\\wallpaper32.exe";
        }
    }

    if (!runningPath.empty() && FileExists(runningPath)) {
        return NormalizePathSlashes(runningPath);
    }

    for (const auto& lib : DetectSteamLibraries()) {
        const std::wstring dir = lib + L"\\steamapps\\common\\wallpaper_engine";
        if (FileExists(dir + L"\\wallpaper64.exe")) return dir + L"\\wallpaper64.exe";
        if (FileExists(dir + L"\\wallpaper32.exe")) return dir + L"\\wallpaper32.exe";
    }

    for (wchar_t drive = L'C'; drive <= L'G'; ++drive) {
        const std::wstring prefix = std::wstring(1, drive) + L":\\";
        for (const wchar_t* rel : {L"Wallpaper Engine", L"Program Files\\Wallpaper Engine",
                                   L"Program Files (x86)\\Wallpaper Engine"}) {
            const std::wstring dir = prefix + rel;
            if (FileExists(dir + L"\\wallpaper64.exe")) return dir + L"\\wallpaper64.exe";
            if (FileExists(dir + L"\\wallpaper32.exe")) return dir + L"\\wallpaper32.exe";
        }
    }
    return {};
}

bool WallpaperEngineBridge::DispatchCommand(const std::wstring& exePath, const std::wstring& args) {
    if (exePath.empty() || !FileExists(exePath)) return false;

    const std::wstring workDir = std::filesystem::path(exePath).parent_path().wstring();
    std::wstring cmdLine = L"\"" + exePath + L"\"";
    if (!args.empty()) {
        cmdLine += L" " + args;
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};

    std::vector<wchar_t> mutableCmd(cmdLine.begin(), cmdLine.end());
    mutableCmd.push_back(L'\0');

    const BOOL ok = CreateProcessW(exePath.c_str(), mutableCmd.data(), nullptr, nullptr, FALSE,
                                   CREATE_NO_WINDOW, nullptr, workDir.empty() ? nullptr : workDir.c_str(),
                                   &si, &pi);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

void WallpaperEngineBridge::Configure(const std::wstring& customExePath,
                                      const std::wstring& customWorkshopDir,
                                      const std::wstring& lastWallpaperFile) {
    if (!m_state) return;
    bool needRefresh = false;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        const std::wstring normExe = NormalizePathSlashes(Str::ExpandEnv(customExePath));
        const std::wstring normWs = NormalizePathSlashes(Str::ExpandEnv(customWorkshopDir));
        if (normExe != m_state->customExePath || normWs != m_state->customWorkshopDir) {
            m_state->customExePath = normExe;
            m_state->customWorkshopDir = normWs;
            needRefresh = true;
        }
        if (!lastWallpaperFile.empty() && m_state->snap.activeWallpaperFile.empty()) {
            m_state->snap.activeWallpaperFile = NormalizePathSlashes(lastWallpaperFile);
        }
    }
    if (needRefresh) {
        RequestRefresh(true);
    }
}

void WallpaperEngineBridge::RequestRefresh(bool force) {
    if (!m_state) return;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        const auto now = std::chrono::steady_clock::now();
        const bool recent = m_state->snap.installed &&
                            std::chrono::duration_cast<std::chrono::seconds>(now - m_state->lastScan).count() < 15;
        if (!force && recent) {
            m_state->snap.running = IsEngineProcessRunning();
            return;
        }
        m_state->snap.scanning = true;
    }

    bool expected = false;
    if (!m_state->scanning.compare_exchange_strong(expected, true)) return;

    auto state = m_state;
    std::thread([state]() {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            ScanWorker(state);
            winrt::uninit_apartment();
        } catch (...) {
        }
        state->scanning.store(false);
    }).detach();
}

void WallpaperEngineBridge::ScanWorker(const std::shared_ptr<SharedState>& state) {
    if (state->shuttingDown.load()) return;

    std::wstring customExe;
    std::wstring customWs;
    std::wstring prevActiveFile;
    std::wstring prevActiveTitle;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        customExe = state->customExePath;
        customWs = state->customWorkshopDir;
        prevActiveFile = state->snap.activeWallpaperFile;
        prevActiveTitle = state->snap.activeWallpaperTitle;
    }

    bool running = false;
    const std::wstring exePath = DetectExePath(customExe, running);
    const bool installed = !exePath.empty();

    struct ScanRoot {
        std::wstring path;
        bool builtin = false;
    };
    std::vector<ScanRoot> roots;
    auto addRoot = [&](const std::wstring& p, bool builtin) {
        if (!DirectoryExists(p)) return;
        std::error_code ec;
        const auto canon = std::filesystem::weakly_canonical(std::filesystem::path(p), ec);
        const std::wstring norm = NormalizePathSlashes(ec ? p : canon.wstring());
        for (const auto& r : roots) {
            if (_wcsicmp(r.path.c_str(), norm.c_str()) == 0) return;
        }
        roots.push_back({norm, builtin});
    };

    if (!customWs.empty()) {
        addRoot(customWs, false);
    }
    if (installed) {
        const std::filesystem::path exeDir = std::filesystem::path(exePath).parent_path();
        addRoot((exeDir / L"..\\..\\workshop\\content\\431960").wstring(), false);
        addRoot((exeDir / L"projects\\myprojects").wstring(), false);
        addRoot((exeDir / L"projects\\defaultprojects").wstring(), true);
    }
    for (const auto& lib : DetectSteamLibraries()) {
        addRoot(lib + L"\\steamapps\\workshop\\content\\431960", false);
    }

    std::wstring primaryWorkshopDir;
    for (const auto& r : roots) {
        if (!r.builtin) {
            primaryWorkshopDir = r.path;
            break;
        }
    }
    if (primaryWorkshopDir.empty() && !roots.empty()) {
        primaryWorkshopDir = roots.front().path;
    }

    std::vector<WallpaperEngineItem> discovered;
    std::unordered_set<std::wstring> seenFiles;
    constexpr size_t kMaxWallpapers = 480;

    for (const auto& root : roots) {
        if (state->shuttingDown.load() || discovered.size() >= kMaxWallpapers) break;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(root.path, ec)) {
            if (ec || !entry.is_directory(ec)) continue;
            const std::filesystem::path projFile = entry.path() / L"project.json";
            if (!std::filesystem::exists(projFile, ec)) continue;

            const std::string rawJson = ReadFileUtf8(projFile);
            auto parsed = ParseProjectJsonContent(rawJson, entry.path().wstring(), root.builtin);
            if (!parsed) continue;

            const std::wstring keyLower = ToLowerCopy(parsed->projectJsonPath);
            if (!seenFiles.insert(keyLower).second) continue;

            const auto ftime = std::filesystem::last_write_time(projFile, ec);
            if (!ec) {
                parsed->lastWriteTicks = static_cast<uint64_t>(ftime.time_since_epoch().count());
            }
            discovered.push_back(std::move(*parsed));
            if (discovered.size() >= kMaxWallpapers) break;
        }
    }

    std::sort(discovered.begin(), discovered.end(),
              [](const WallpaperEngineItem& a, const WallpaperEngineItem& b) {
                  if (a.isBuiltin != b.isBuiltin) return !a.isBuiltin;
                  if (a.lastWriteTicks != b.lastWriteTicks) return a.lastWriteTicks > b.lastWriteTicks;
                  return _wcsicmp(a.title.c_str(), b.title.c_str()) < 0;
              });

    if (prevActiveFile.empty() && installed) {
        prevActiveFile = TryReadActiveWallpaperFromConfig(exePath);
    }
    if (!prevActiveFile.empty()) {
        for (const auto& it : discovered) {
            if (_wcsicmp(it.projectJsonPath.c_str(), prevActiveFile.c_str()) == 0 ||
                ToLowerCopy(it.projectJsonPath).find(ToLowerCopy(it.id + L"\\project.json")) !=
                    std::wstring::npos &&
                    ToLowerCopy(prevActiveFile).find(ToLowerCopy(it.id + L"\\project.json")) !=
                        std::wstring::npos) {
                prevActiveFile = it.projectJsonPath;
                prevActiveTitle = it.title;
                break;
            }
        }
    }

    if (state->shuttingDown.load()) return;
    std::lock_guard<std::mutex> lock(state->mutex);
    state->snap.installed = installed;
    state->snap.running = running;
    state->snap.scanning = false;
    state->snap.exePath = exePath;
    state->snap.workshopDir = primaryWorkshopDir;
    state->snap.activeWallpaperFile = prevActiveFile;
    state->snap.activeWallpaperTitle = prevActiveTitle;
    state->snap.items = std::move(discovered);
    state->lastScan = std::chrono::steady_clock::now();
}

WallpaperEngineSnapshot WallpaperEngineBridge::Snapshot() const {
    if (!m_state) return {};
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->snap;
}

bool WallpaperEngineBridge::ApplyWallpaper(const std::wstring& projectJsonPath, const std::wstring& title,
                                           int monitorIndex) {
    if (!m_state || projectJsonPath.empty()) return false;
    std::wstring exePath;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        exePath = m_state->snap.exePath;
    }
    if (exePath.empty()) {
        bool running = false;
        exePath = DetectExePath(L"", running);
    }
    if (exePath.empty()) return false;

    const std::wstring args = BuildControlArguments(L"openWallpaper", projectJsonPath, monitorIndex);
    if (!DispatchCommand(exePath, args)) return false;

    std::lock_guard<std::mutex> lock(m_state->mutex);
    m_state->snap.running = true;
    m_state->snap.paused = false;
    m_state->manuallyPaused = false;
    m_state->snap.activeWallpaperFile = NormalizePathSlashes(projectJsonPath);
    if (!title.empty()) {
        m_state->snap.activeWallpaperTitle = title;
    } else {
        for (const auto& it : m_state->snap.items) {
            if (_wcsicmp(it.projectJsonPath.c_str(), m_state->snap.activeWallpaperFile.c_str()) == 0) {
                m_state->snap.activeWallpaperTitle = it.title;
                break;
            }
        }
    }
    return true;
}

bool WallpaperEngineBridge::SetPaused(bool paused) {
    if (!m_state) return false;
    std::wstring exePath;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        exePath = m_state->snap.exePath;
    }
    if (exePath.empty()) return false;
    const std::wstring args = BuildControlArguments(paused ? L"pause" : L"play");
    if (!DispatchCommand(exePath, args)) return false;

    std::lock_guard<std::mutex> lock(m_state->mutex);
    m_state->snap.paused = paused;
    m_state->manuallyPaused = paused;
    m_state->autoPausedByFullscreen = false;
    return true;
}

bool WallpaperEngineBridge::TogglePlayPause() {
    if (!m_state) return false;
    bool curPaused = false;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        curPaused = m_state->snap.paused;
    }
    return SetPaused(!curPaused);
}

bool WallpaperEngineBridge::SetMuted(bool muted) {
    if (!m_state) return false;
    std::wstring exePath;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        exePath = m_state->snap.exePath;
    }
    if (exePath.empty()) return false;
    const std::wstring args = BuildControlArguments(muted ? L"mute" : L"unmute");
    if (!DispatchCommand(exePath, args)) return false;

    std::lock_guard<std::mutex> lock(m_state->mutex);
    m_state->snap.muted = muted;
    return true;
}

bool WallpaperEngineBridge::ToggleMute() {
    if (!m_state) return false;
    bool curMuted = false;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        curMuted = m_state->snap.muted;
    }
    return SetMuted(!curMuted);
}

bool WallpaperEngineBridge::NextWallpaper() {
    if (!m_state) return false;
    std::wstring exePath;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        exePath = m_state->snap.exePath;
    }
    if (exePath.empty()) return false;
    return DispatchCommand(exePath, BuildControlArguments(L"nextWallpaper"));
}

bool WallpaperEngineBridge::OpenWallpaperEngineUI() {
    if (!m_state) return false;
    std::wstring exePath;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        exePath = m_state->snap.exePath;
    }
    if (exePath.empty()) {
        bool running = false;
        exePath = DetectExePath(L"", running);
    }
    if (exePath.empty()) return false;

    const std::filesystem::path uiExe = std::filesystem::path(exePath).parent_path() / L"bin\\ui32.exe";
    const std::wstring target = FileExists(uiExe.wstring()) ? uiExe.wstring() : exePath;
    const std::wstring workDir = std::filesystem::path(target).parent_path().wstring();
    const HINSTANCE h = ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, workDir.c_str(), SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(h) > 32;
}

bool WallpaperEngineBridge::StartEngine() {
    if (!m_state) return false;
    std::wstring exePath;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        exePath = m_state->snap.exePath;
    }
    if (exePath.empty()) {
        bool running = false;
        exePath = DetectExePath(L"", running);
    }
    if (!exePath.empty() && FileExists(exePath)) {
        const std::wstring workDir = std::filesystem::path(exePath).parent_path().wstring();
        const HINSTANCE h =
            ShellExecuteW(nullptr, L"open", exePath.c_str(), nullptr, workDir.c_str(), SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(h) > 32) {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            m_state->snap.running = true;
            return true;
        }
    }
    const HINSTANCE h = ShellExecuteW(nullptr, L"open", L"steam://rungameid/431960", nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(h) > 32;
}

void WallpaperEngineBridge::SetFullscreenAutoPaused(bool fullscreen) {
    if (!m_state) return;
    std::wstring exePath;
    bool shouldSend = false;
    bool sendPause = false;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        if (!m_state->snap.installed || !m_state->snap.running || m_state->snap.exePath.empty()) return;
        exePath = m_state->snap.exePath;
        if (fullscreen) {
            if (!m_state->manuallyPaused && !m_state->snap.paused) {
                m_state->snap.paused = true;
                m_state->autoPausedByFullscreen = true;
                shouldSend = true;
                sendPause = true;
            }
        } else {
            if (m_state->autoPausedByFullscreen) {
                m_state->snap.paused = false;
                m_state->autoPausedByFullscreen = false;
                shouldSend = true;
                sendPause = false;
            }
        }
    }
    if (shouldSend) {
        DispatchCommand(exePath, BuildControlArguments(sendPause ? L"pause" : L"play"));
    }
}
