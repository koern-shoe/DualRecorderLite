# DualRecorderLite

一次点击，**同时录制屏幕与摄像头，产出两个独立的 MP4 文件**。  
单文件约 **302 KB**，零第三方依赖（不需要 Python、ffmpeg、VC 运行库），Windows 10/11 x64 双击即用。

## 特性

- **双路同步独立输出**：`screen_YYYYMMDD_HHMMSS.mp4` + `camera_YYYYMMDD_HHMMSS.mp4`，共用同一帧节拍
- **原生 Media Foundation 编码**：H.264/MP4 直接落盘；摄像头通过 MF Source Reader 采集，原生支持 MJPG / YUY2 等格式（物理摄像头与虚拟摄像头均可）
- **轻量零依赖**：原生 Win32 + GDI + Media Foundation，仅链接 Windows 系统自带 DLL，无需管理员权限
- **灵活设置**：全屏（含多屏虚拟桌面）或自定义区域、15/24/30/60 FPS、摄像头设备与输出分辨率选择、镜像开关
- **全局 `F9` 热键**：不聚焦窗口也能开始 / 停止
- **默认输出到 exe 所在目录**：放到桌面、下载目录或 U 盘都能直接用
- 无安装、无账号、无网络请求、无遥测

## 使用

1. 下载 `DualRecorderLite.exe`（或使用 `build.bat` 自行编译）
2. 双击运行，按需设置输出目录、录制区域、FPS、摄像头设备
3. 点击「开始录制」或按 `F9`，再按一次 `F9` 停止并保存

自动生成一对同时间戳文件：纯屏幕视频 + 纯摄像头视频。

## 系统要求

- Windows 10 / 11 x64（需系统自带 Media Foundation）
- 摄像头设备（可选；无摄像头时会给出明确提示）

## 从源码编译

需要 MinGW-w64 GCC（C++17，含 `mfapi.h`、`libmf`、`libmfplat`、`libmfreadwrite`）。

在项目根目录执行：

```bat
build.bat
```

或手动编译：

```bat
g++ -std=c++17 -Os -s -static -municode -mwindows -finput-charset=UTF-8 -fexec-charset=UTF-8 ^
    src\dualrec_lite.cpp -o DualRecorderLite.exe ^
    -lmf -lmfplat -lmfreadwrite -lmfuuid -lole32 -loleaut32 -lgdi32 -lshlwapi
```

> 注意：`src\dualrec_lite.cpp` 为 UTF-8 with BOM，编译时需带 `-finput-charset=UTF-8 -fexec-charset=UTF-8` 以保证中文界面正确。

命令行自测模式（无界面，录 N 秒后输出 `lite_result.txt`）：

```bat
DualRecorderLite.exe --test 3
```

## 已知限制

- 若摄像头被腾讯会议 / OBS 等程序**独占**，会弹出中文提示，需先关闭占用程序
- 屏幕采集使用 GDI BitBlt；全屏独占的 DirectX / DXGI 游戏可能录到黑屏
- 目前只录制画面，不含音频轨

## License

MIT — 详见 [LICENSE](LICENSE)。

---

## English

A tiny native Windows recorder that captures **screen and webcam as two separate MP4 files** in one click. ~302 KB single exe, zero third-party dependencies, no Python / ffmpeg / runtime install required.

**Usage**: run `DualRecorderLite.exe`, choose options, press `F9` (or click Start) to start/stop. Files `screen_*.mp4` and `camera_*.mp4` are saved next to the exe by default.

**Build**: MinGW-w64 GCC, run `build.bat` (see commands above). MIT licensed.
