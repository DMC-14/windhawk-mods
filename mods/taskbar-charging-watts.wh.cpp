// ==WindhawkMod==
// @id              taskbar-charging-watts
// @name            Taskbar Charging Watts Indicator
// @description     Displays real-time battery charging and discharging wattage on the Windows 11 taskbar with flexible anchor, offset, and drag positioning.
// @version         1.1.1
// @author          Custom
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -lsetupapi -lgdiplus -lgdi32 -luser32 -ladvapi32 -lshell32
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Taskbar Charging Watts Indicator

Displays live battery charging (`+W`) and discharging (`-W`) power on the Windows 11 taskbar.

## Positioning Options
1. **Anchor + Pixel offsets**: Choose Left, Center, or Right edge as the anchor and fine-tune with X/Y offsets.
2. **Drag with mouse**: Set Positioning Mode to `Drag with mouse (Unlocked)`, drag the highlighted pill anywhere on the taskbar, then switch to `Keep dragged position (Locked)` to save and make it click-through again.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- positioningMode: offset
  $name: Positioning mode
  $description: Use Anchor + Pixel offsets, or unlock to drag the pill directly on the taskbar with your mouse.
  $options:
  - offset: Anchor + Pixel offsets
  - drag_unlocked: Drag with mouse (Unlocked)
  - drag_locked: Keep dragged position (Locked)
- anchor: left
  $name: Horizontal anchor
  $description: Reference edge on the taskbar (used in Anchor + Pixel offsets mode).
  $options:
  - left: Left edge
  - center: Center
  - right: Right edge (system tray side)
- offsetX: 175
  $name: Horizontal offset (px)
  $description: Distance from the chosen anchor at 100% DPI. Positive moves inward from Left/Right edges, or right from Center.
- offsetY: 0
  $name: Vertical offset (px)
  $description: Fine vertical adjustment relative to the taskbar center.
- refreshIntervalMs: 1500
  $name: Refresh interval (ms)
  $description: How often battery wattage is polled (500 to 10000 ms).
- showWhenDischarging: true
  $name: Show when discharging
  $description: Display battery drain wattage when unplugged. Disable to show only while charging/plugged in.
- showPercentage: false
  $name: Show battery percentage
  $description: Append the current battery percentage next to the wattage reading.
- showBackgroundPill: true
  $name: Show background pill
  $description: Draw a subtle translucent rounded pill behind the text.
- fontSize: 13
  $name: Font size (px)
  $description: Base text size at 100% DPI scaling.
*/
// ==/WindhawkModSettings==

#include <windows.h>
#include <winioctl.h>
#include <poclass.h>
#include <setupapi.h>
#include <shellapi.h>
#include <gdiplus.h>

#include <atomic>
#include <cmath>
#include <cwchar>
#include <mutex>
#include <vector>

#ifndef BATTERY_UNKNOWN_RATE
#define BATTERY_UNKNOWN_RATE 0x80000000
#endif

static const GUID kGuidDeviceBattery = {
    0x72631e54, 0x78a4, 0x11d0, {0xbc, 0xf7, 0x00, 0xaa, 0x00, 0xb7, 0xb3, 0x2a}
};

constexpr wchar_t kWindowClassName[] = L"WindhawkTaskbarChargingWattsWnd";
constexpr UINT_PTR kTimerBatteryPoll = 1;
constexpr UINT_PTR kTimerPositionSync = 2;
constexpr UINT kMsgSettingsChanged = WM_APP + 1;

enum class PositionMode {
    Offset,
    DragUnlocked,
    DragLocked
};

enum class AnchorEdge {
    Left,
    Center,
    Right
};

struct ModSettings {
    PositionMode positioningMode = PositionMode::Offset;
    AnchorEdge anchor = AnchorEdge::Left;
    int offsetX = 175;
    int offsetY = 0;
    int refreshIntervalMs = 1500;
    bool showWhenDischarging = true;
    bool showPercentage = false;
    bool showBackgroundPill = true;
    int fontSize = 13;
};

struct BatteryReading {
    bool hasBattery = false;
    bool rateValid = false;
    bool isCharging = false;
    bool isDischarging = false;
    bool onAcPower = false;
    double watts = 0.0;
    int percent = -1;
};

static std::mutex g_settingsMutex;
static ModSettings g_settings;
static std::atomic<bool> g_stopRequested{false};
static std::atomic<HWND> g_overlayHwnd{nullptr};
static HANDLE g_workerThread = nullptr;

// UI-thread-only state
static BatteryReading g_lastReading;
static int g_wndWidth = 100;
static int g_wndHeight = 32;
static int g_currentPosX = 0;
static int g_currentPosY = 0;
static bool g_isDragging = false;
static int g_dragStartCursorX = 0;
static int g_dragStartCursorY = 0;
static int g_dragStartWndX = 0;
static int g_dragStartWndY = 0;

static int MaxInt(int a, int b) {
    return a > b ? a : b;
}

static int ClampInt(int value, int low, int high) {
    if (value < low) return low;
    if (value > high) return high;
    return value;
}

static ModSettings GetSettingsSnapshot() {
    std::lock_guard<std::mutex> lock(g_settingsMutex);
    return g_settings;
}

static void LoadSettings() {
    ModSettings s;

    PCWSTR modeStr = Wh_GetStringSetting(L"positioningMode");
    if (modeStr) {
        if (std::wcscmp(modeStr, L"drag_unlocked") == 0) {
            s.positioningMode = PositionMode::DragUnlocked;
        } else if (std::wcscmp(modeStr, L"drag_locked") == 0) {
            s.positioningMode = PositionMode::DragLocked;
        } else {
            s.positioningMode = PositionMode::Offset;
        }
        Wh_FreeStringSetting(modeStr);
    }

    PCWSTR anchorStr = Wh_GetStringSetting(L"anchor");
    if (anchorStr) {
        if (std::wcscmp(anchorStr, L"center") == 0) {
            s.anchor = AnchorEdge::Center;
        } else if (std::wcscmp(anchorStr, L"right") == 0) {
            s.anchor = AnchorEdge::Right;
        } else {
            s.anchor = AnchorEdge::Left;
        }
        Wh_FreeStringSetting(anchorStr);
    }

    s.offsetX = Wh_GetIntSetting(L"offsetX");
    s.offsetY = Wh_GetIntSetting(L"offsetY");
    s.refreshIntervalMs = ClampInt(Wh_GetIntSetting(L"refreshIntervalMs"), 500, 10000);
    s.showWhenDischarging = Wh_GetIntSetting(L"showWhenDischarging") != 0;
    s.showPercentage = Wh_GetIntSetting(L"showPercentage") != 0;
    s.showBackgroundPill = Wh_GetIntSetting(L"showBackgroundPill") != 0;
    s.fontSize = ClampInt(Wh_GetIntSetting(L"fontSize"), 9, 24);

    std::lock_guard<std::mutex> lock(g_settingsMutex);
    g_settings = s;
}

static UINT GetTaskbarDpi(HWND hTaskbar) {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static auto pGetDpiForWindow = reinterpret_cast<GetDpiForWindowFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    if (pGetDpiForWindow && hTaskbar) {
        UINT dpi = pGetDpiForWindow(hTaskbar);
        if (dpi > 0) return dpi;
    }
    return 96;
}

static bool IsSystemLightTheme() {
    DWORD value = 0;
    DWORD size = sizeof(value);
    if (RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"SystemUsesLightTheme",
            RRF_RT_REG_DWORD,
            nullptr,
            &value,
            &size) == ERROR_SUCCESS) {
        return value != 0;
    }
    return false;
}

static void UpdateWindowInteractivity(HWND hwnd, bool draggable) {
    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    LONG_PTR targetStyle = draggable
        ? (exStyle & ~WS_EX_TRANSPARENT)
        : (exStyle | WS_EX_TRANSPARENT);

    if (exStyle != targetStyle) {
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, targetStyle);
        SetWindowPos(
            hwnd, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
}

static BatteryReading QueryBatteryPower() {
    BatteryReading result;

    SYSTEM_POWER_STATUS sps = {};
    if (GetSystemPowerStatus(&sps)) {
        if (sps.BatteryLifePercent <= 100) {
            result.percent = static_cast<int>(sps.BatteryLifePercent);
        }
        result.onAcPower = (sps.ACLineStatus == 1);
    }

    HDEVINFO hDevInfo = SetupDiGetClassDevsW(
        &kGuidDeviceBattery, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hDevInfo == INVALID_HANDLE_VALUE) {
        return result;
    }

    double netWatts = 0.0;
    bool anyRateValid = false;

    for (DWORD index = 0;; ++index) {
        SP_DEVICE_INTERFACE_DATA did = {};
        did.cbSize = sizeof(did);
        if (!SetupDiEnumDeviceInterfaces(
                hDevInfo, nullptr, &kGuidDeviceBattery, index, &did)) {
            break;
        }

        DWORD requiredSize = 0;
        SetupDiGetDeviceInterfaceDetailW(
            hDevInfo, &did, nullptr, 0, &requiredSize, nullptr);
        if (requiredSize == 0) continue;

        std::vector<BYTE> buffer(requiredSize);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        if (!SetupDiGetDeviceInterfaceDetailW(
                hDevInfo, &did, detail, requiredSize, nullptr, nullptr)) {
            continue;
        }

        HANDLE hBattery = CreateFileW(
            detail->DevicePath,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);

        if (hBattery == INVALID_HANDLE_VALUE) continue;

        DWORD waitTimeout = 0;
        ULONG batteryTag = 0;
        DWORD bytesReturned = 0;

        if (DeviceIoControl(
                hBattery,
                IOCTL_BATTERY_QUERY_TAG,
                &waitTimeout,
                sizeof(waitTimeout),
                &batteryTag,
                sizeof(batteryTag),
                &bytesReturned,
                nullptr) &&
            batteryTag != 0) {
            BATTERY_WAIT_STATUS bws = {};
            bws.BatteryTag = batteryTag;
            BATTERY_STATUS bs = {};

            if (DeviceIoControl(
                    hBattery,
                    IOCTL_BATTERY_QUERY_STATUS,
                    &bws,
                    sizeof(bws),
                    &bs,
                    sizeof(bs),
                    &bytesReturned,
                    nullptr)) {
                result.hasBattery = true;

                if (bs.PowerState & BATTERY_POWER_ON_LINE) {
                    result.onAcPower = true;
                }

                bool charging = (bs.PowerState & BATTERY_CHARGING) != 0;
                bool discharging = (bs.PowerState & BATTERY_DISCHARGING) != 0;

                if (charging) result.isCharging = true;
                if (discharging) result.isDischarging = true;

                if (static_cast<ULONG>(bs.Rate) != BATTERY_UNKNOWN_RATE) {
                    anyRateValid = true;
                    double magWatts = std::fabs(static_cast<double>(bs.Rate)) / 1000.0;
                    if (charging) {
                        netWatts += magWatts;
                    } else if (discharging) {
                        netWatts -= magWatts;
                    } else if (bs.Rate > 0) {
                        netWatts += magWatts;
                    } else if (bs.Rate < 0) {
                        netWatts -= magWatts;
                    }
                }
            }
        }

        CloseHandle(hBattery);
    }

    SetupDiDestroyDeviceInfoList(hDevInfo);

    result.rateValid = anyRateValid;
    result.watts = netWatts;
    return result;
}

static bool ShouldHideIndicator(HWND hTaskbar, const ModSettings& settings, const BatteryReading& reading) {
    if (!hTaskbar || !IsWindowVisible(hTaskbar)) return true;

    if (settings.positioningMode != PositionMode::DragUnlocked) {
        if (!reading.hasBattery) return true;
        if (!settings.showWhenDischarging && !reading.isCharging && !reading.onAcPower) {
            return true;
        }
    }

    RECT tbRect = {};
    if (!GetWindowRect(hTaskbar, &tbRect)) return true;

    HMONITOR hMon = MonitorFromWindow(hTaskbar, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMon, &mi)) {
        int visibleHeight = mi.rcMonitor.bottom - tbRect.top;
        if (visibleHeight < 16 || tbRect.top >= mi.rcMonitor.bottom - 4) {
            return true;
        }
    }

    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&state))) {
        if (state == QUNS_BUSY ||
            state == QUNS_RUNNING_D3D_FULL_SCREEN ||
            state == QUNS_PRESENTATION_MODE) {
            return true;
        }
    }

    HWND hFg = GetForegroundWindow();
    if (hFg && hFg != hTaskbar && hFg != g_overlayHwnd.load()) {
        wchar_t cls[64] = {};
        GetClassNameW(hFg, cls, 64);
        if (std::wcscmp(cls, L"Progman") != 0 &&
            std::wcscmp(cls, L"WorkerW") != 0 &&
            std::wcscmp(cls, L"Shell_TrayWnd") != 0 &&
            std::wcscmp(cls, L"Shell_SecondaryTrayWnd") != 0) {
            if (MonitorFromWindow(hFg, MONITOR_DEFAULTTONEAREST) == hMon) {
                RECT fgRect = {};
                if (GetWindowRect(hFg, &fgRect)) {
                    if (fgRect.left <= mi.rcMonitor.left &&
                        fgRect.top <= mi.rcMonitor.top &&
                        fgRect.right >= mi.rcMonitor.right &&
                        fgRect.bottom >= mi.rcMonitor.bottom) {
                        return true;
                    }
                }
            }
        }
    }

    return false;
}

static void ComputeTargetPosition(
    const RECT& tbRect,
    UINT dpi,
    int width,
    int height,
    const ModSettings& settings,
    int& outX,
    int& outY) {

    int tbWidth = tbRect.right - tbRect.left;
    int tbHeight = tbRect.bottom - tbRect.top;
    int baseY = tbRect.top + ((tbHeight - height) / 2);

    bool useSavedDrag =
        (settings.positioningMode == PositionMode::DragUnlocked ||
         settings.positioningMode == PositionMode::DragLocked) &&
        Wh_GetIntValue(L"hasDragPos", 0) != 0;

    if (useSavedDrag) {
        int relX96 = Wh_GetIntValue(L"dragOffsetX", settings.offsetX);
        int relY96 = Wh_GetIntValue(L"dragOffsetY", settings.offsetY);
        outX = tbRect.left + MulDiv(relX96, static_cast<int>(dpi), 96);
        outY = baseY + MulDiv(relY96, static_cast<int>(dpi), 96);
    } else {
        int scaledX = MulDiv(settings.offsetX, static_cast<int>(dpi), 96);
        int scaledY = MulDiv(settings.offsetY, static_cast<int>(dpi), 96);

        switch (settings.anchor) {
            case AnchorEdge::Center:
                outX = tbRect.left + ((tbWidth - width) / 2) + scaledX;
                break;
            case AnchorEdge::Right:
                outX = tbRect.right - width - scaledX;
                break;
            case AnchorEdge::Left:
            default:
                outX = tbRect.left + scaledX;
                break;
        }
        outY = baseY + scaledY;
    }

    int maxX = MaxInt(static_cast<int>(tbRect.left), static_cast<int>(tbRect.right) - width);
    int maxY = MaxInt(static_cast<int>(tbRect.top), static_cast<int>(tbRect.bottom) - height);
    outX = ClampInt(outX, static_cast<int>(tbRect.left), maxX);
    outY = ClampInt(outY, static_cast<int>(tbRect.top), maxY);
}

static void AddRoundedRect(Gdiplus::GraphicsPath& path, Gdiplus::RectF rect, float radius) {
    float d = radius * 2.0f;
    if (d > rect.Width) d = rect.Width;
    if (d > rect.Height) d = rect.Height;
    path.AddArc(rect.X, rect.Y, d, d, 180.0f, 90.0f);
    path.AddArc(rect.X + rect.Width - d, rect.Y, d, d, 270.0f, 90.0f);
    path.AddArc(rect.X + rect.Width - d, rect.Y + rect.Height - d, d, d, 0.0f, 90.0f);
    path.AddArc(rect.X, rect.Y + rect.Height - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

static void RenderAndPosition(HWND hwnd, HWND hTaskbar, const BatteryReading& reading) {
    ModSettings settings = GetSettingsSnapshot();
    bool isDragUnlocked = (settings.positioningMode == PositionMode::DragUnlocked);
    UpdateWindowInteractivity(hwnd, isDragUnlocked);

    if (ShouldHideIndicator(hTaskbar, settings, reading)) {
        ShowWindow(hwnd, SW_HIDE);
        return;
    }

    RECT tbRect = {};
    if (!GetWindowRect(hTaskbar, &tbRect)) return;

    UINT dpi = GetTaskbarDpi(hTaskbar);
    float scale = static_cast<float>(dpi) / 96.0f;
    bool lightTheme = IsSystemLightTheme();

    // Format wattage label safely with explicit buffer size
    wchar_t labelBuf[64] = {};
    double absWatts = std::fabs(reading.watts);
    if (!reading.hasBattery) {
        std::swprintf(labelBuf, 64, L"No Batt");
    } else if (!reading.rateValid) {
        std::swprintf(labelBuf, 64, L"%ls", reading.onAcPower ? L"AC" : L"-- W");
    } else if (reading.isCharging && absWatts >= 0.05) {
        std::swprintf(labelBuf, 64, L"+%.1f W", absWatts);
    } else if (reading.isDischarging && absWatts >= 0.05) {
        std::swprintf(labelBuf, 64, L"-%.1f W", absWatts);
    } else if (reading.onAcPower) {
        std::swprintf(labelBuf, 64, L"0.0 W");
    } else {
        std::swprintf(labelBuf, 64, L"%.1f W", absWatts);
    }

    if (settings.showPercentage && reading.percent >= 0) {
        size_t len = std::wcslen(labelBuf);
        if (len < 63) {
            std::swprintf(labelBuf + len, 64 - len, L" \u00B7 %d%%", reading.percent);
        }
    }

    Gdiplus::FontFamily varFamily(L"Segoe UI Variable Text");
    Gdiplus::FontFamily fallbackFamily(L"Segoe UI");
    const Gdiplus::FontFamily* activeFamily =
        varFamily.IsAvailable() ? &varFamily : &fallbackFamily;

    Gdiplus::Font font(
        activeFamily,
        static_cast<Gdiplus::REAL>(settings.fontSize) * scale,
        Gdiplus::FontStyleRegular,
        Gdiplus::UnitPixel);

    HDC hdcScreen = GetDC(nullptr);
    Gdiplus::Bitmap measureBmp(1, 1, PixelFormat32bppPARGB);
    Gdiplus::Graphics measureG(&measureBmp);
    measureG.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

    Gdiplus::StringFormat sf(Gdiplus::StringFormat::GenericTypographic());
    sf.SetFormatFlags(Gdiplus::StringFormatFlagsMeasureTrailingSpaces | Gdiplus::StringFormatFlagsNoWrap);

    Gdiplus::RectF textBounds;
    measureG.MeasureString(labelBuf, -1, &font, Gdiplus::PointF(0, 0), &sf, &textBounds);

    float padX = 10.0f * scale;
    float iconSize = 11.0f * scale;
    float iconGap = 6.0f * scale;
    int tbHeight = tbRect.bottom - tbRect.top;

    int width = static_cast<int>(std::ceil(padX + iconSize + iconGap + textBounds.Width + padX));
    int pillHeight = static_cast<int>(std::ceil(textBounds.Height + 12.0f * scale));
    int maxPillHeight = tbHeight - static_cast<int>(8.0f * scale);
    if (maxPillHeight > 20 && pillHeight > maxPillHeight) {
        pillHeight = maxPillHeight;
    }

    g_wndWidth = width;
    g_wndHeight = pillHeight;

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -pillHeight;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* pBits = nullptr;
    HBITMAP hBmp = CreateDIBSection(hdcScreen, &bmi, DIB_RGB_COLORS, &pBits, nullptr, 0);
    if (!hBmp || !pBits) {
        ReleaseDC(nullptr, hdcScreen);
        return;
    }

    ZeroMemory(pBits, static_cast<size_t>(width) * static_cast<size_t>(pillHeight) * 4);

    {
        Gdiplus::Bitmap bmp(width, pillHeight, width * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(pBits));
        Gdiplus::Graphics g(&bmp);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

        if (settings.showBackgroundPill || isDragUnlocked) {
            Gdiplus::GraphicsPath path;
            Gdiplus::RectF pillRect(0.5f, 0.5f, static_cast<float>(width) - 1.5f, static_cast<float>(pillHeight) - 1.5f);
            AddRoundedRect(path, pillRect, 6.0f * scale);

            Gdiplus::SolidBrush bgBrush(
                lightTheme ? Gdiplus::Color(isDragUnlocked ? 210 : 175, 250, 250, 250)
                           : Gdiplus::Color(isDragUnlocked ? 185 : 135, 36, 36, 36));
            Gdiplus::Pen borderPen(
                isDragUnlocked
                    ? Gdiplus::Color(220, 96, 205, 255)
                    : (lightTheme ? Gdiplus::Color(40, 0, 0, 0) : Gdiplus::Color(42, 255, 255, 255)),
                isDragUnlocked ? 1.5f : 1.0f);

            if (isDragUnlocked) {
                borderPen.SetDashStyle(Gdiplus::DashStyleDash);
            }

            g.FillPath(&bgBrush, &path);
            g.DrawPath(&borderPen, &path);
        }

        Gdiplus::Color accentColor;
        if (reading.isCharging) {
            accentColor = lightTheme ? Gdiplus::Color(255, 15, 123, 15)
                                     : Gdiplus::Color(255, 108, 203, 95);
        } else if (reading.onAcPower) {
            accentColor = lightTheme ? Gdiplus::Color(255, 0, 95, 184)
                                     : Gdiplus::Color(255, 96, 205, 255);
        } else {
            accentColor = lightTheme ? Gdiplus::Color(255, 157, 93, 0)
                                     : Gdiplus::Color(255, 252, 225, 0);
        }

        Gdiplus::SolidBrush accentBrush(accentColor);
        float ix = padX;
        float iy = (static_cast<float>(pillHeight) - iconSize) * 0.5f;

        if (reading.isCharging || reading.onAcPower) {
            Gdiplus::PointF bolt[6] = {
                {ix + iconSize * 0.58f, iy + iconSize * 0.04f},
                {ix + iconSize * 0.14f, iy + iconSize * 0.56f},
                {ix + iconSize * 0.48f, iy + iconSize * 0.56f},
                {ix + iconSize * 0.40f, iy + iconSize * 0.96f},
                {ix + iconSize * 0.86f, iy + iconSize * 0.44f},
                {ix + iconSize * 0.52f, iy + iconSize * 0.44f}
            };
            g.FillPolygon(&accentBrush, bolt, 6);
        } else {
            float dotSize = 7.0f * scale;
            float dx = ix + (iconSize - dotSize) * 0.5f;
            float dy = (static_cast<float>(pillHeight) - dotSize) * 0.5f;
            g.FillEllipse(&accentBrush, dx, dy, dotSize, dotSize);
        }

        Gdiplus::SolidBrush textBrush(
            lightTheme ? Gdiplus::Color(255, 24, 24, 24)
                       : Gdiplus::Color(255, 245, 245, 245));

        float textX = padX + iconSize + iconGap;
        float textY = (static_cast<float>(pillHeight) - textBounds.Height) * 0.5f;
        g.DrawString(labelBuf, -1, &font, Gdiplus::PointF(textX, textY), &sf, &textBrush);
    }

    int posX = 0;
    int posY = 0;
    if (g_isDragging) {
        posX = g_currentPosX;
        posY = g_currentPosY;
    } else {
        ComputeTargetPosition(tbRect, dpi, width, pillHeight, settings, posX, posY);
        g_currentPosX = posX;
        g_currentPosY = posY;
    }

    HDC hdcMem = CreateCompatibleDC(hdcScreen);
    HGDIOBJ hOldBmp = SelectObject(hdcMem, hBmp);

    POINT ptSrc = {0, 0};
    POINT ptDst = {posX, posY};
    SIZE sizeWnd = {width, pillHeight};
    BLENDFUNCTION bf = {};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat = AC_SRC_ALPHA;

    UpdateLayeredWindow(hwnd, hdcScreen, &ptDst, &sizeWnd, hdcMem, &ptSrc, 0, &bf, ULW_ALPHA);

    SetWindowPos(
        hwnd,
        HWND_TOPMOST,
        posX,
        posY,
        width,
        pillHeight,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);

    SelectObject(hdcMem, hOldBmp);
    DeleteDC(hdcMem);
    DeleteObject(hBmp);
    ReleaseDC(nullptr, hdcScreen);
}

static void FinishDragAndSave(HWND hwnd) {
    if (!g_isDragging) return;
    g_isDragging = false;
    if (GetCapture() == hwnd) {
        ReleaseCapture();
    }

    HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!hTaskbar) return;

    RECT tbRect = {};
    if (!GetWindowRect(hTaskbar, &tbRect)) return;

    UINT dpi = GetTaskbarDpi(hTaskbar);
    int tbHeight = tbRect.bottom - tbRect.top;
    int baseY = tbRect.top + ((tbHeight - g_wndHeight) / 2);

    int relX96 = MulDiv(g_currentPosX - tbRect.left, 96, static_cast<int>(dpi));
    int relY96 = MulDiv(g_currentPosY - baseY, 96, static_cast<int>(dpi));

    Wh_SetIntValue(L"dragOffsetX", relX96);
    Wh_SetIntValue(L"dragOffsetY", relY96);
    Wh_SetIntValue(L"hasDragPos", 1);
}

static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            ModSettings s = GetSettingsSnapshot();
            SetTimer(hwnd, kTimerBatteryPoll, static_cast<UINT>(s.refreshIntervalMs), nullptr);
            SetTimer(hwnd, kTimerPositionSync, 300, nullptr);
            g_lastReading = QueryBatteryPower();
            HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
            RenderAndPosition(hwnd, hTaskbar, g_lastReading);
            return 0;
        }
        case WM_SETCURSOR: {
            ModSettings s = GetSettingsSnapshot();
            if (s.positioningMode == PositionMode::DragUnlocked) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                return TRUE;
            }
            break;
        }
        case WM_LBUTTONDOWN: {
            ModSettings s = GetSettingsSnapshot();
            if (s.positioningMode == PositionMode::DragUnlocked) {
                POINT pt = {};
                GetCursorPos(&pt);
                g_isDragging = true;
                g_dragStartCursorX = pt.x;
                g_dragStartCursorY = pt.y;
                g_dragStartWndX = g_currentPosX;
                g_dragStartWndY = g_currentPosY;
                SetCapture(hwnd);
                return 0;
            }
            break;
        }
        case WM_MOUSEMOVE: {
            if (g_isDragging) {
                HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
                RECT tbRect = {};
                if (hTaskbar && GetWindowRect(hTaskbar, &tbRect)) {
                    POINT pt = {};
                    GetCursorPos(&pt);

                    int newX = g_dragStartWndX + (pt.x - g_dragStartCursorX);
                    int newY = g_dragStartWndY + (pt.y - g_dragStartCursorY);

                    int maxX = MaxInt(static_cast<int>(tbRect.left), static_cast<int>(tbRect.right) - g_wndWidth);
                    int maxY = MaxInt(static_cast<int>(tbRect.top), static_cast<int>(tbRect.bottom) - g_wndHeight);

                    g_currentPosX = ClampInt(newX, static_cast<int>(tbRect.left), maxX);
                    g_currentPosY = ClampInt(newY, static_cast<int>(tbRect.top), maxY);

                    SetWindowPos(
                        hwnd,
                        HWND_TOPMOST,
                        g_currentPosX,
                        g_currentPosY,
                        0,
                        0,
                        SWP_NOACTIVATE | SWP_NOSIZE);
                }
                return 0;
            }
            break;
        }
        case WM_LBUTTONUP:
        case WM_CAPTURECHANGED: {
            if (g_isDragging) {
                FinishDragAndSave(hwnd);
                return 0;
            }
            break;
        }
        case WM_TIMER: {
            if (g_isDragging) return 0;
            HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
            if (wParam == kTimerBatteryPoll) {
                g_lastReading = QueryBatteryPower();
                RenderAndPosition(hwnd, hTaskbar, g_lastReading);
            } else if (wParam == kTimerPositionSync) {
                ModSettings s = GetSettingsSnapshot();
                if (ShouldHideIndicator(hTaskbar, s, g_lastReading)) {
                    if (IsWindowVisible(hwnd)) {
                        ShowWindow(hwnd, SW_HIDE);
                    }
                } else {
                    RenderAndPosition(hwnd, hTaskbar, g_lastReading);
                }
            }
            return 0;
        }
        case kMsgSettingsChanged: {
            if (g_isDragging) {
                FinishDragAndSave(hwnd);
            }
            ModSettings s = GetSettingsSnapshot();
            SetTimer(hwnd, kTimerBatteryPoll, static_cast<UINT>(s.refreshIntervalMs), nullptr);
            g_lastReading = QueryBatteryPower();
            HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
            RenderAndPosition(hwnd, hTaskbar, g_lastReading);
            return 0;
        }
        case WM_SETTINGCHANGE:
        case WM_DISPLAYCHANGE: {
            if (!g_isDragging) {
                HWND hTaskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
                RenderAndPosition(hwnd, hTaskbar, g_lastReading);
            }
            return 0;
        }
        case WM_DESTROY: {
            KillTimer(hwnd, kTimerBatteryPoll);
            KillTimer(hwnd, kTimerPositionSync);
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static DWORD WINAPI OverlayThreadProc(LPVOID) {
    HWND hTaskbar = nullptr;
    for (int i = 0; i < 40 && !g_stopRequested.load(); ++i) {
        hTaskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (hTaskbar) break;
        Sleep(250);
    }

    if (!hTaskbar || g_stopRequested.load()) {
        return 0;
    }

    DWORD trayPid = 0;
    GetWindowThreadProcessId(hTaskbar, &trayPid);
    if (trayPid != GetCurrentProcessId()) {
        return 0;
    }

    Gdiplus::GdiplusStartupInput gdiplusStartupInput;
    ULONG_PTR gdiplusToken = 0;
    if (Gdiplus::GdiplusStartup(&gdiplusToken, &gdiplusStartupInput, nullptr) != Gdiplus::Ok) {
        return 0;
    }

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OverlayWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kWindowClassName;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
        kWindowClassName,
        L"",
        WS_POPUP,
        0, 0, 120, 32,
        nullptr,
        nullptr,
        hInst,
        nullptr);

    if (hwnd) {
        g_overlayHwnd.store(hwnd);

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        g_overlayHwnd.store(nullptr);
    }

    UnregisterClassW(kWindowClassName, hInst);
    Gdiplus::GdiplusShutdown(gdiplusToken);
    return 0;
}

BOOL Wh_ModInit() {
    LoadSettings();
    g_stopRequested.store(false);

    g_workerThread = CreateThread(nullptr, 0, OverlayThreadProc, nullptr, 0, nullptr);
    return g_workerThread != nullptr;
}

void Wh_ModUninit() {
    g_stopRequested.store(true);
    HWND hwnd = g_overlayHwnd.load();
    if (hwnd) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    if (g_workerThread) {
        WaitForSingleObject(g_workerThread, 3000);
        CloseHandle(g_workerThread);
        g_workerThread = nullptr;
    }
}

void Wh_ModSettingsChanged() {
    LoadSettings();
    HWND hwnd = g_overlayHwnd.load();
    if (hwnd) {
        PostMessageW(hwnd, kMsgSettingsChanged, 0, 0);
    }
}
// ==WindhawkMod==
// @id              taskbar-charging-watts
// @name            Taskbar Charging Watts Indicator
// @description     Displays real-time battery charging and discharging wattage on the Windows 11 taskbar with flexible anchor, offset, and drag positioning.
// @version         1.1.1
// @author          YourName
// @github          https://github.com/your-github-username
// @homepage        https://your-portfolio-or-site.com
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -lsetupapi -lgdiplus -lgdi32 -luser32 -ladvapi32 -lshell32
// ==/WindhawkMod==
