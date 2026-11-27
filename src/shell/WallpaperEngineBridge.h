#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

struct WallpaperEngineItem {
    std::wstring id;
    std::wstring title;
    std::wstring type;             // "scene" | "video" | "web" | "application"
    std::wstring projectJsonPath;  // project.json 完整路径（用于 -control openWallpaper -file）
    std::wstring previewPath;      // 预览图路径（preview.jpg / preview.gif / preview.png）
    bool isBuiltin = false;
    uint64_t lastWriteTicks = 0;
};

struct WallpaperEngineSnapshot {
    bool installed = false;
    bool running = false;
    bool paused = false;
    bool muted = false;
    bool scanning = false;
    std::wstring exePath;
    std::wstring workshopDir;
    std::wstring activeWallpaperFile;
    std::wstring activeWallpaperTitle;
    std::vector<WallpaperEngineItem> items;
};

// Wallpaper Engine 深度适配与联动桥接器：
// 1. 进程与桌面背景窗口识别（防止 Dock 误判全屏隐藏、防止桌面小组件被 WorkerW 覆盖、防止被识别为普通任务栏窗口）
// 2. 自动探测 Steam / Wallpaper Engine 安装路径与创意工坊 431960 目录（支持多盘符 libraryfolders.vdf 与手动覆盖）
// 3. 异步扫描创意工坊与本地壁纸 project.json，支持通过官方 CLI (-control) 秒切壁纸、播放/暂停、静音、下一张
class WallpaperEngineBridge {
public:
    WallpaperEngineBridge();
    WallpaperEngineBridge(const WallpaperEngineBridge&) = delete;
    WallpaperEngineBridge& operator=(const WallpaperEngineBridge&) = delete;
    ~WallpaperEngineBridge();

    void Configure(const std::wstring& customExePath, const std::wstring& customWorkshopDir,
                   const std::wstring& lastWallpaperFile);
    void RequestRefresh(bool force = false);
    WallpaperEngineSnapshot Snapshot() const;

    bool ApplyWallpaper(const std::wstring& projectJsonPath, const std::wstring& title = L"",
                        int monitorIndex = -1);
    bool TogglePlayPause();
    bool SetPaused(bool paused);
    bool ToggleMute();
    bool SetMuted(bool muted);
    bool NextWallpaper();
    bool OpenWallpaperEngineUI();
    bool StartEngine();

    // 全屏应用/游戏自动联动暂停（仅当未被用户手动暂停时生效，退出全屏后自动恢复）
    void SetFullscreenAutoPaused(bool fullscreen);

    // ---- 静态兼容性判定与纯函数解析接口（供防冲突模块与单元测试调用）----
    static bool IsWallpaperEngineProcessName(std::wstring_view exeNameLower);
    static bool IsWallpaperEngineWindow(HWND hwnd);
    static std::vector<std::wstring> ParseSteamLibraryFoldersVdf(const std::string& vdfUtf8);
    static std::optional<WallpaperEngineItem> ParseProjectJsonContent(const std::string& jsonUtf8,
                                                                      const std::wstring& dirPath,
                                                                      bool isBuiltin);
    static std::wstring BuildControlArguments(const std::wstring& command,
                                              const std::wstring& filePath = L"",
                                              int monitorIndex = -1);
    static std::wstring FriendlyTypeLabel(const std::wstring& type);

private:
    struct SharedState {
        mutable std::mutex mutex;
        WallpaperEngineSnapshot snap;
        std::wstring customExePath;
        std::wstring customWorkshopDir;
        std::chrono::steady_clock::time_point lastScan{};
        std::atomic<bool> scanning{false};
        std::atomic<bool> shuttingDown{false};
        bool manuallyPaused = false;
        bool autoPausedByFullscreen = false;
    };

    static void ScanWorker(const std::shared_ptr<SharedState>& state);
    static std::wstring DetectExePath(const std::wstring& customExePath, bool& outRunning);
    static bool IsEngineProcessRunning(std::wstring* outRunningExePath = nullptr);
    static std::vector<std::wstring> DetectSteamLibraries();
    static bool DispatchCommand(const std::wstring& exePath, const std::wstring& args);

    std::shared_ptr<SharedState> m_state;
};
