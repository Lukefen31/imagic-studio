/*
* SPDX-FileCopyrightText: 1999 Matthias Elter <me@kde.org>
* SPDX-FileCopyrightText: 2002 Patrick Julien <freak@codepimps.org>
* SPDX-FileCopyrightText: 2015 Boudewijn Rempt <boud@valdyas.org>
*
*  SPDX-License-Identifier: GPL-2.0-or-later
*
*  This program is distributed in the hope that it will be useful,
*  but WITHOUT ANY WARRANTY; without even the implied warranty of
*  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
*  GNU General Public License for more details.
*
*  You should have received a copy of the GNU General Public License
*  along with this program; if not, write to the Free Software
*  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
*/

#include <KLocalizedTranslator>
#include <QByteArray>
#include <QDate>
#include <QDir>
#include <QLibraryInfo>
#include <QLocale>
#include <QMessageBox>
#include <QOperatingSystemVersion>
#include <QPixmap>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSettings>
#include <QStandardPaths>
#include <QString>
#include <QThread>
#include <QTranslator>
#include <QImageReader>

#include <kaboutdata.h>

#include <KisApplication.h>
#include <KisMainWindow.h>
#include <KisSupportedArchitectures.h>
#include <KisUsageLogger.h>
#include <KoConfig.h>
#include <KoResourcePaths.h>
#include <kis_config.h>
#include <kis_debug.h>
#include <kis_image_config.h>
#include <opengl/kis_opengl.h>
#include "KritaVersionWrapper.h"

#include "KisApplicationArguments.h"
#include "KisDocument.h"
#include "KisPart.h"
#include "KisUiFont.h"
#include "input/KisQtWidgetsTweaker.h"
#include "kis_splash_screen.h"
#include "config-qt-patches-present.h"

#ifdef Q_OS_ANDROID
#include <QtAndroid>
#include <KisAndroidCrashHandler.h>
#include <KisAndroidUtils.h>
#endif

#if defined Q_OS_WIN
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
// this include is Qt5-only, the switch to WinTab is embedded in Qt
#  include "config_qt5_has_wintab_switch.h"
#else
#  include <QtGui/private/qguiapplication_p.h>
#  include <QtGui/qpa/qplatformintegration.h>
#endif
#include <windows.h>
#include <winuser.h>
#include <dialogs/KisDlgCustomTabletResolution.h>
#include "config-high-dpi-scale-factor-rounding-policy.h"
#include "config-set-has-border-in-full-screen-default.h"
#ifdef HAVE_SET_HAS_BORDER_IN_FULL_SCREEN_DEFAULT
#include <QtPlatformHeaders/QWindowsWindowFunctions>
#endif
#include <QLibrary>
#include <QTimer>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#endif

#ifdef Q_OS_MACOS
#include "libs/macosutils/KisMacosEntitlements.h"
#include "libs/macosutils/KisMacosSystemProber.h"
#endif

#ifdef Q_OS_HAIKU
#include <unistd.h>
#include <sys/types.h>
#include <signal.h>
#endif

#if defined HAVE_KCRASH
#include <kcrash.h>
#elif defined USE_DRMINGW
namespace
{
template<typename T, typename U>
inline T cast_to_function(U v) noexcept
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    return reinterpret_cast<T>(reinterpret_cast<void *>(v));
}

void tryInitDrMingw()
{
    const QString pathStr = QDir(QCoreApplication::applicationDirPath()).absoluteFilePath("exchndl.dll");

    QLibrary hMod(pathStr);
    if (!hMod.load()) {
        return;
    }

    using ExcHndlSetLogFileNameA_type = BOOL(APIENTRY *)(const char *);

    // No need to call ExcHndlInit since the crash handler is installed on DllMain
    const auto myExcHndlSetLogFileNameA = cast_to_function<ExcHndlSetLogFileNameA_type>(hMod.resolve("ExcHndlSetLogFileNameA"));
    if (!myExcHndlSetLogFileNameA) {
        return;
    }

    // Set the log file path to %LocalAppData%\kritacrash.log
    const QString logFile = QDir(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)).absoluteFilePath("imagic-studiocrash.log");
    const QByteArray logFilePath = QDir::toNativeSeparators(logFile).toLocal8Bit();
    myExcHndlSetLogFileNameA(logFilePath.data());
}
} // namespace
#endif

namespace
{

void installTranslators(KisApplication &app);

} // namespace

#ifdef Q_OS_WIN
namespace
{
using pSetDisplayAutoRotationPreferences_t = decltype(&SetDisplayAutoRotationPreferences);

void resetRotation()
{
    QLibrary user32Lib("user32");
    if (!user32Lib.load()) {
        qWarning() << "Failed to load user32.dll! This really should not happen.";
        return;
    }
    auto pSetDisplayAutoRotationPreferences = cast_to_function<pSetDisplayAutoRotationPreferences_t>(user32Lib.resolve("SetDisplayAutoRotationPreferences"));
    if (!pSetDisplayAutoRotationPreferences) {
        dbgKrita << "Failed to load function SetDisplayAutoRotationPreferences";
        return;
    }
    bool result = pSetDisplayAutoRotationPreferences(ORIENTATION_PREFERENCE_NONE);
    dbgKrita << "SetDisplayAutoRotationPreferences(ORIENTATION_PREFERENCE_NONE) returned" << result;
}
} // namespace

/**
 * imagic studio startup guard.
 *
 * Upstream Krita can die before it shows any window (a crash inside a
 * graphics driver while probing OpenGL renderers, a qFatal, an abort) and
 * on Windows 10 that is completely silent: no window, no dialog, and the
 * process is gone before anyone opens Task Manager. The guard makes every
 * one of those paths visible:
 *
 * - the stage this launch has reached is persisted to imagic-studiodisplayrc
 *   before each risky step, so the next launch knows how far the last one
 *   got and can pick a safer graphics mode;
 * - an unhandled-exception filter, an abort handler and a fatal-message
 *   handler catch hard failures. During startup they relaunch studio (which
 *   then escalates to the next safe graphics level); after three tries, or
 *   once the window is up, they show a message box instead of vanishing.
 *
 * A graphics crash after startup is remembered too: the next launch uses a
 * different renderer. After a number of clean runs in a safe level the
 * normal graphics mode is tried again by itself.
 *
 * Only one instance per executable starts up at a time: the others wait until
 * it listens, then pass their files to it (see waitForInstance()).
 *
 * Safe graphics levels: 1 = ANGLE Direct3D 11 only (no desktop OpenGL
 * probing), 2 = ANGLE WARP software rasterizer, 3 = WARP plus the
 * QPainter canvas (no OpenGL canvas at all).
 */
namespace imagicStartup
{
enum Stage : LONG {
    StageBoot = 0,
    StageGlProbe,
    StageAppInit,
    StageWindow,
    StageRunning,
    StageDone,
};

const char *stageName(LONG stage)
{
    switch (stage) {
    case StageGlProbe: return "gl_probe";
    case StageAppInit: return "app_init";
    case StageWindow: return "window";
    case StageRunning: return "running";
    case StageDone: return "closed";
    default: return "boot";
    }
}

bool isStartupStageName(const QString &name)
{
    return name == QLatin1String("gl_probe") || name == QLatin1String("app_init") || name == QLatin1String("window");
}

/// Written by failHard() for a graphics crash after the window was up.
bool isGraphicsCrashName(const QString &name)
{
    return name == QLatin1String("gpu_crash") || name == QLatin1String("gpu_crash_gl");
}

constexpr int kMaxRelaunches = 3;
constexpr int kMaxSafeLevel = 3;
constexpr int kCleanRunsBeforeRetry = 5;
constexpr int kMaxCleanRunsBeforeRetry = 40;

volatile LONG g_stage = StageBoot;
volatile LONG g_reported = 0;
volatile LONG g_inFilter = 0;
bool g_ownsMarker = true;
bool g_desktopGL = false;
HANDLE g_instanceMutex = nullptr;
HANDLE g_instanceReady = nullptr;
wchar_t g_exePath[MAX_PATH * 4] = {0};
wchar_t g_logDir[MAX_PATH * 4] = {0};
wchar_t g_fatalText[1024] = {0};
LPTOP_LEVEL_EXCEPTION_FILTER g_chainedFilter = nullptr;
wchar_t g_rcPath[MAX_PATH * 4] = {0};
void *volatile g_faultAddress = nullptr;
void *g_testFaultAddress = nullptr;
QtMessageHandler g_previousMessageHandler = nullptr;

int envInt(const wchar_t *name)
{
    wchar_t buf[32] = {0};
    const DWORD n = GetEnvironmentVariableW(name, buf, 32);
    if (n == 0 || n >= 32) return 0;
    return _wtoi(buf);
}

void setEnvInt(const wchar_t *name, unsigned long value)
{
    wchar_t buf[32] = {0};
    _snwprintf(buf, 31, L"%lu", value);
    SetEnvironmentVariableW(name, buf);
}

bool relaunchSelf(bool afterCrash = true)
{
    if (!g_exePath[0]) return false;

    if (afterCrash) {
        setEnvInt(L"IMAGIC_STUDIO_RELAUNCH", static_cast<unsigned long>(envInt(L"IMAGIC_STUDIO_RELAUNCH") + 1));
    }
    setEnvInt(L"IMAGIC_STUDIO_PARENT_PID", GetCurrentProcessId());

    static wchar_t commandLine[32768];
    wcsncpy(commandLine, GetCommandLineW(), 32767);
    commandLine[32767] = 0;

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));

    AllowSetForegroundWindow(ASFW_ANY);
    if (!CreateProcessW(g_exePath, commandLine, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

/// True when the crashing instruction sits in a graphics driver or a GL/D3D
/// runtime. Only reads static buffers and Win32 module info, so it is safe to
/// call from the unhandled-exception filter.
bool faultInGraphicsModule()
{
    if (!g_faultAddress) return false;
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(g_faultAddress), &module) || !module) {
        return false;
    }
    wchar_t path[MAX_PATH * 2] = {0};
    if (!GetModuleFileNameW(module, path, MAX_PATH * 2 - 1)) return false;
    const wchar_t *base = wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    static wchar_t lower[128];
    wcsncpy(lower, base, 127);
    lower[127] = 0;
    _wcslwr(lower);
    // Matched from the start of the file name only: NVIDIA, AMD, Intel,
    // Qualcomm, VMware, then the OpenGL, ANGLE, Direct3D, DXGI and Vulkan runtimes.
    static const wchar_t *const kGraphicsModules[] = {
        L"nvoglv", L"nvwgf2um", L"nvd3dum", L"nvldumd", L"nvgpucomp",
        L"atio6axx", L"atioglxx", L"atidxx", L"atiumd", L"aticfx", L"amdxx", L"amdxc", L"amdxn", L"amdvlk", L"amdihk",
        L"igd10", L"igd12", L"igdum", L"igdgmm", L"igdfcl", L"igc32", L"igc64", L"igvk",
        L"qcdx", L"qcgl", L"vm3dum", L"vm3dgl",
        L"opengl32", L"libgallium", L"libglesv2", L"libegl", L"d3d9", L"d3d10", L"d3d11", L"d3d12",
        L"d3dcompiler_", L"dxgi.", L"dxcore.", L"vulkan-1.",
    };
    for (const wchar_t *prefix : kGraphicsModules) {
        if (wcsncmp(lower, prefix, wcslen(prefix)) == 0) return true;
    }
    // Intel's OpenGL drivers: ig9icd64.dll, ig11icd64.dll, igxelpicd64.dll, ...
    return wcsncmp(lower, L"ig", 2) == 0 && (wcsstr(lower, L"icd64.") || wcsstr(lower, L"icd32."));
}

[[noreturn]] void failHard(DWORD code)
{
    if (InterlockedExchange(&g_reported, 1)) {
        TerminateProcess(GetCurrentProcess(), 3);
    }

    // New launches now wait until this process is gone instead of passing
    // their files to it.
    if (g_instanceReady) ResetEvent(g_instanceReady);

    const LONG stage = g_stage;
    const bool duringStartup = stage >= StageGlProbe && stage <= StageWindow;

    if (duringStartup && g_ownsMarker && envInt(L"IMAGIC_STUDIO_RELAUNCH") < kMaxRelaunches && relaunchSelf()) {
        TerminateProcess(GetCurrentProcess(), 3);
    }

    // The window has been up for a while, so the startup recovery above does not
    // apply. If the fault is inside a graphics driver or a GL/D3D runtime (first
    // paint or texture upload of a big photo, for example), remember it so the
    // next launch uses a different renderer instead of crashing the same way
    // again. Other crashes leave the graphics settings alone.
    const bool graphicsCrashAfterStart = !duringStartup && stage == StageRunning && g_ownsMarker && faultInGraphicsModule();
    if (graphicsCrashAfterStart && g_rcPath[0]) {
        WritePrivateProfileStringW(L"imagicStartup", L"stage", g_desktopGL ? L"gpu_crash_gl" : L"gpu_crash", g_rcPath);
    }

    static wchar_t message[4096];
    _snwprintf(message, 4095,
               L"imagic studio %ls and had to close.\n\n"
               L"Error code: 0x%08lX (stage: %hs)%ls%ls\n\n"
               L"What usually helps:\n"
               L"1. Install the latest graphics driver for your PC (from Intel, AMD, NVIDIA or your laptop maker), restart Windows, then open imagic studio again.\n"
               L"2. If it still closes, email snap@imagic.ink and attach imagic-studio.log and imagic-studiocrash.log from this folder:\n%ls%ls",
               duringStartup ? L"could not start" : L"ran into a problem",
               code,
               stageName(stage),
               g_fatalText[0] ? L"\nDetails: " : L"",
               g_fatalText,
               g_logDir,
               graphicsCrashAfterStart ? L"\n\nThe crash happened inside the graphics driver. The next time you open imagic studio it will use a safer graphics mode." : L"");
    message[4095] = 0;
    MessageBoxW(nullptr, message, L"imagic studio", MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
    TerminateProcess(GetCurrentProcess(), 3);
    ExitProcess(3);
}

LONG WINAPI unhandledExceptionFilter(EXCEPTION_POINTERS *info)
{
    // DrMingw's filter (installed later) may chain back into this one.
    if (InterlockedExchange(&g_inFilter, 1)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (g_chainedFilter) {
        // Let DrMingw write imagic-studiocrash.log first.
        g_chainedFilter(info);
    }
    const DWORD code = (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionCode : 0;
    g_faultAddress = g_testFaultAddress ? g_testFaultAddress
                  : (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionAddress : nullptr;
    failHard(code);
}

void abortHandler(int)
{
    failHard(0xC0000409);
}

void messageHandler(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    if (type == QtFatalMsg) {
        const QString text = message.left(1000);
        text.toWCharArray(g_fatalText);
        g_fatalText[qMin(text.size(), 1000)] = 0;
        if (g_previousMessageHandler) {
            g_previousMessageHandler(QtWarningMsg, context, message);
        }
        failHard(0xC0000409);
    }
    if (g_previousMessageHandler) {
        g_previousMessageHandler(type, context, message);
    }
}

/// Called first thing in krita_main: no Qt objects exist yet.
void installCrashGuards()
{
    GetModuleFileNameW(nullptr, g_exePath, MAX_PATH * 4 - 1);
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", g_logDir, MAX_PATH * 4 - 1);
    if (n == 0 || n >= MAX_PATH * 4 - 1) {
        wcsncpy(g_logDir, L"%LOCALAPPDATA%", MAX_PATH * 4 - 1);
    }
    SetUnhandledExceptionFilter(unhandledExceptionFilter);
    signal(SIGABRT, abortHandler);
    g_previousMessageHandler = qInstallMessageHandler(messageHandler);
}

/// Called after DrMingw installed its own filter, so ours stays in charge
/// of the visible message and DrMingw still writes its crash log.
void reinstallCrashFilter()
{
    LPTOP_LEVEL_EXCEPTION_FILTER previous = SetUnhandledExceptionFilter(unhandledExceptionFilter);
    if (previous && previous != unhandledExceptionFilter) {
        g_chainedFilter = previous;
    }
}

void setStage(QSettings &rc, LONG stage)
{
    // A crash is being reported on another thread: keep what it recorded.
    if (g_reported) return;
    g_stage = stage;
    if (!g_ownsMarker) return;
    rc.setValue("imagicStartup/stage", QString::fromLatin1(stageName(stage)));
    rc.setValue("imagicStartup/pid", static_cast<qulonglong>(GetCurrentProcessId()));
    rc.sync();
}

/// Support and test hook: IMAGIC_STUDIO_TEST_CRASH=<stage>[:<below level>]
/// crashes on purpose at that stage (only while the safe level is below the
/// given level), to exercise the recovery path end to end.
void maybeTestCrash(const char *stage, int safeLevel)
{
    const QString spec = qEnvironmentVariable("IMAGIC_STUDIO_TEST_CRASH");
    if (spec.isEmpty()) return;
    const QStringList parts = spec.split(':');
    if (parts.first() != QLatin1String(stage)) return;
    const int belowLevel = parts.size() > 1 ? parts[1].toInt() : kMaxSafeLevel + 1;
    if (safeLevel >= belowLevel) return;
    if (QLatin1String(stage) == QLatin1String("running_gpu")) {
        // Pretend the fault sits inside the OpenGL runtime, to test the
        // graphics-crash-after-start recovery without a real driver bug.
        if (HMODULE gl = LoadLibraryW(L"opengl32.dll")) {
            g_testFaultAddress = reinterpret_cast<void *>(GetProcAddress(gl, "glFlush"));
        }
    }
    volatile int *nowhere = nullptr;
    *nowhere = 1;
}

bool isOurProcessAlive(qulonglong pid)
{
    if (!pid || pid == GetCurrentProcessId()) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!h) return false;
    bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    if (alive) {
        wchar_t image[MAX_PATH * 4] = {0};
        DWORD size = MAX_PATH * 4 - 1;
        alive = QueryFullProcessImageNameW(h, 0, image, &size) && _wcsicmp(image, g_exePath) == 0;
    }
    CloseHandle(h);
    return alive;
}

bool onlyIntelGpu(QString *adapters)
{
    DISPLAY_DEVICEW dd;
    bool sawAny = false;
    bool allIntel = true;
    for (DWORD i = 0;; ++i) {
        ZeroMemory(&dd, sizeof(dd));
        dd.cb = sizeof(dd);
        if (!EnumDisplayDevicesW(nullptr, i, &dd, 0)) break;
        if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
        const QString name = QString::fromWCharArray(dd.DeviceString);
        if (!adapters->contains(name)) {
            *adapters += (adapters->isEmpty() ? QString() : QStringLiteral(", ")) + name;
        }
        sawAny = true;
        if (!name.contains(QLatin1String("Intel"), Qt::CaseInsensitive)) {
            allIntel = false;
        }
    }
    return sawAny && allIntel;
}

HANDLE g_waitDone = nullptr;
DWORD g_waitNoticeThread = 0;

/// Tells the user why nothing happens when the other instance does not answer
/// for a minute. One message for all waiting instances: whoever shows it holds
/// a mutex, for a while longer after it is closed, and the others stay quiet.
/// The instance itself keeps waiting, so its files are not lost.
DWORD WINAPI waitNoticeThread(LPVOID mutexName)
{
    if (WaitForSingleObject(g_waitDone, 60000) != WAIT_TIMEOUT) return 0;
    HANDLE notice = CreateMutexW(nullptr, FALSE, static_cast<const wchar_t *>(mutexName));
    if (!notice || WaitForSingleObject(notice, 0) == WAIT_TIMEOUT) return 0;
    MessageBoxW(nullptr,
                L"imagic studio is still starting. If nothing happens, close it in Task Manager and open it again.",
                L"imagic studio", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
    WaitForSingleObject(g_waitDone, 30000);
    ReleaseMutex(notice);
    CloseHandle(notice);
    return 0;
}

BOOL CALLBACK closeNotice(HWND window, LPARAM)
{
    PostMessageW(window, WM_CLOSE, 0, 0);
    return TRUE;
}

/// Called before anything is probed or written. Returns true if this process
/// is the one that starts up, false if another instance is ready to take our
/// files. Waits while another instance is starting or still exiting.
/// The mutex is released by Windows when its owner ends, however it ends.
bool waitForInstance()
{
    // A relaunch from the crash guard: let the crashed parent finish first.
    const int parentPid = envInt(L"IMAGIC_STUDIO_PARENT_PID");
    if (parentPid) {
        HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(parentPid));
        if (h) {
            WaitForSingleObject(h, 10000);
            CloseHandle(h);
        }
        SetEnvironmentVariableW(L"IMAGIC_STUDIO_PARENT_PID", nullptr);
    }

    // Same scope as QtSingleApplication: this executable in this session.
    unsigned long long hash = 1469598103934665603ULL;
    for (const wchar_t *c = g_exePath; *c; ++c) {
        hash = (hash ^ towlower(*c)) * 1099511628211ULL;
    }
    wchar_t name[96];
    _snwprintf(name, 95, L"Local\\imagic-studio-instance-%016llx", hash);
    name[95] = 0;
    g_instanceMutex = CreateMutexW(nullptr, FALSE, name);
    wcscat(name, L"-ready");
    g_instanceReady = CreateEventW(nullptr, TRUE, FALSE, name);
    if (!g_instanceMutex || !g_instanceReady) return true;

    const HANDLE handles[] = {g_instanceMutex, g_instanceReady};
    if (WaitForSingleObject(g_instanceMutex, 0) == WAIT_TIMEOUT) {
        static wchar_t noticeName[96];
        _snwprintf(noticeName, 95, L"Local\\imagic-studio-instance-%016llx-notice", hash);
        g_waitDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (HANDLE thread = CreateThread(nullptr, 0, waitNoticeThread, noticeName, 0, &g_waitNoticeThread)) {
            CloseHandle(thread);
        }
        if (WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) return false;
        SetEvent(g_waitDone);
        EnumThreadWindows(g_waitNoticeThread, closeNotice, 0);
    }
    ResetEvent(g_instanceReady);
    return true;
}

/// True once no other instance is running or starting any more.
bool otherInstanceEnded()
{
    if (WaitForSingleObject(g_instanceMutex, 500) == WAIT_TIMEOUT) return false;
    ReleaseMutex(g_instanceMutex);
    return true;
}

/// The other instance ended before it took our files: start again from the
/// beginning, as the instance that starts up.
void restartAsFirstInstance()
{
    if (relaunchSelf(false)) {
        TerminateProcess(GetCurrentProcess(), 0);
    }
}

struct Decision {
    int safeLevel = 0;
    bool recovered = false;
    bool graphicsCrash = false;
    QString previousStage;
};

/// Reads what the previous launch got to and decides the graphics mode.
Decision decide(QSettings &rc, bool firstInstance)
{
    Decision d;
    QDir::toNativeSeparators(rc.fileName()).left(MAX_PATH * 4 - 1).toWCharArray(g_rcPath);

    d.previousStage = rc.value("imagicStartup/stage").toString();
    const qulonglong previousPid = rc.value("imagicStartup/pid", 0).toULongLong();
    const QString renderer = rc.value("OpenGLRenderer").toString();
    d.safeLevel = qBound(0, rc.value("imagicStartup/safeLevel", 0).toInt(), kMaxSafeLevel);

    // Another studio process is running and owns the marker: leave it alone.
    // Holding the mutex rules that out, even if the pid is still winding down.
    if (!firstInstance || (!g_instanceReady && isOurProcessAlive(previousPid))) {
        g_ownsMarker = false;
        return d;
    }

    // The user picked another renderer in Settings since we forced one:
    // their choice wins and the safe level starts over.
    if (d.safeLevel > 0 &&
        renderer != rc.value("imagicStartup/safeRenderer").toString()) {
        d.safeLevel = 0;
        rc.remove("imagicStartup/retryLevel");
        rc.remove("imagicStartup/retryAfter");
        rc.remove("imagicStartup/cleanRuns");
    }

    // The level to go back to if normal graphics, tried again, still crash.
    const int retryLevel = qBound(0, rc.value("imagicStartup/retryLevel", 0).toInt(), kMaxSafeLevel);
    const int retryAfter = qBound(kCleanRunsBeforeRetry,
                                  rc.value("imagicStartup/retryAfter", kCleanRunsBeforeRetry).toInt(),
                                  kMaxCleanRunsBeforeRetry);

    d.graphicsCrash = isGraphicsCrashName(d.previousStage);
    if (d.graphicsCrash || isStartupStageName(d.previousStage)) {
        const int from = d.safeLevel;
        // Level 1 is the same Direct3D 11 renderer as the default, so after a
        // crash in it only software rendering is really different.
        const int next = d.previousStage == QLatin1String("gpu_crash") ? qMax(from + 1, 2) : from + 1;
        d.safeLevel = qMin(from == 0 ? qMax(next, retryLevel) : next, kMaxSafeLevel);
        d.recovered = true;
        if (from == 0) {
            rc.setValue("imagicStartup/normalRenderer", renderer);
            if (retryLevel > 0) {
                rc.setValue("imagicStartup/retryAfter", qMin(retryAfter * 2, kMaxCleanRunsBeforeRetry));
            }
        }
        rc.setValue("imagicStartup/cleanRuns", 0);
    } else if (rc.value("imagicStartup/cleanRuns", 0).toInt() >= retryAfter) {
        rc.setValue("imagicStartup/cleanRuns", 0);
        if (d.safeLevel > 0) {
            // Enough clean runs: try normal graphics again.
            rc.setValue("imagicStartup/retryLevel", d.safeLevel);
            d.safeLevel = 0;
            const QString normal = rc.value("imagicStartup/normalRenderer").toString();
            if (normal.isEmpty()) {
                rc.remove("OpenGLRenderer");
            } else {
                rc.setValue("OpenGLRenderer", normal);
            }
        } else {
            // Normal graphics work again: forget the old crash.
            rc.remove("imagicStartup/retryLevel");
            rc.remove("imagicStartup/retryAfter");
        }
    }

    const int forced = envInt(L"IMAGIC_STUDIO_SAFE_GRAPHICS");
    if (forced > 0) {
        d.safeLevel = qMin(forced, kMaxSafeLevel);
    }

    if (d.safeLevel > 0) {
        const QString safeRenderer = d.safeLevel == 1 ? QStringLiteral("angle")
                               : d.safeLevel == 2 ? QStringLiteral("software")
                                                  : QStringLiteral("none");
        rc.setValue("OpenGLRenderer", safeRenderer);
        rc.setValue("imagicStartup/safeRenderer", safeRenderer);
    }
    rc.setValue("imagicStartup/safeLevel", d.safeLevel);
    rc.sync();
    return d;
}

/// The window was up and studio closed normally.
void countCleanRun(QSettings &rc)
{
    if (!g_ownsMarker || g_reported || g_stage != StageRunning) return;
    if (rc.value("imagicStartup/safeLevel", 0).toInt() == 0 && rc.value("imagicStartup/retryLevel", 0).toInt() == 0) return;
    rc.setValue("imagicStartup/cleanRuns", rc.value("imagicStartup/cleanRuns", 0).toInt() + 1);
}
} // namespace imagicStartup
#endif

#ifdef Q_OS_ANDROID
extern "C" JNIEXPORT void JNICALL
Java_org_krita_android_JNIWrappers_saveState(JNIEnv* /*env*/,
                                             jobject /*obj*/,
                                             jint    /*n*/)
{
    if (!KisPart::exists()) return;

    KisPart *kisPart = KisPart::instance();
    QList<QPointer<KisDocument>> list = kisPart->documents();
    for (QPointer<KisDocument> &doc: list)
    {
        doc->autoSaveOnPause();
    }

    const QString configPath = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    QSettings kritarc(configPath + QStringLiteral("/imagic-studiodisplayrc"), QSettings::IniFormat);
    kritarc.setValue("canvasState", "OPENGL_SUCCESS");
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_krita_android_JNIWrappers_hasMainWindowLoaded(JNIEnv * /*env*/,
                                                       jobject /*obj*/,
                                                       jint /*n*/)
{
    if (!KisPart::exists()) {
        return false;
    }

    KisMainWindow *mainWindow = KisPart::instance()->currentMainwindow();
    return (bool)mainWindow;
}

extern "C" JNIEXPORT void JNICALL
Java_org_krita_android_JNIWrappers_openFileFromIntent(JNIEnv* /*env*/,
                                                      jobject /*obj*/,
                                                      jstring str)
{
    QAndroidJniObject jUri(str);
    if (jUri.isValid()) {
        QString uri = jUri.toString();
        QMetaObject::invokeMethod(KisApplication::instance(), "fileOpenRequested",
                                  Qt::QueuedConnection, Q_ARG(QString, uri));
    }
}

#define MAIN_EXPORT __attribute__ ((visibility ("default")))
#define MAIN_FN main
#elif defined Q_OS_WIN
#define MAIN_EXPORT __declspec(dllexport)
#define MAIN_FN krita_main
#else
#define MAIN_EXPORT
#define MAIN_FN main
#endif

extern "C" MAIN_EXPORT int MAIN_FN(int argc, char **argv)
{
#ifdef Q_OS_WIN
    // imagic studio: never die silently. Must run before anything else.
    imagicStartup::installCrashGuards();

    // Batch exports run beside an open studio, everything else shares it.
    bool batchProcess = false;
    for (int i = 1; i < argc; ++i) {
        batchProcess |= strncmp(argv[i], "--export", 8) == 0;
    }
    const bool firstInstance = batchProcess || imagicStartup::waitForInstance();
#endif

    // imagic studio identity: set before anything opens a config file or a
    // standard path. With the upstream name "krita" we shared %APPDATA%\krita,
    // kritarc and krita.log with any real Krita on the machine.
    QCoreApplication::setApplicationName(QStringLiteral("imagic-studio"));
    QCoreApplication::setOrganizationName(QString());

#ifdef Q_OS_ANDROID
    KisAndroidUtils::performInitialSetup();
#endif

#ifdef Q_OS_WIN
    // Fix QCommandLineParser help output with UTF-8 codepage:
    if (GetACP() == CP_UTF8) {
        SetConsoleOutputCP(CP_UTF8);
    }
#endif

    bool runningInKDE = !qgetenv("KDE_FULL_SESSION").isEmpty();

#if defined HAVE_X11
    if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "xcb");
    }
#elif defined Q_OS_WIN
    if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "windows:darkmode=1");
    }
#endif

    // Workaround a bug in QNetworkManager
    qputenv("QT_BEARER_POLL_TIMEOUT", QByteArray::number(-1));

    // A per-user unique string, without /, because QLocalServer cannot use names with a / in it
    // imagic studio: our own single-instance key. Sharing upstream's "Krita5"
    // key made a launch hand off to any running krita.exe and exit silently.
    QString key = "imagicstudio1" + QStandardPaths::writableLocation(QStandardPaths::HomeLocation).replace("/", "_");
    key = key.replace(":", "_").replace("\\","_");

    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts, true);

    QCoreApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings, true);
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    //Does nothing on Qt6.
    QCoreApplication::setAttribute(Qt::AA_UseHighDpiPixmaps, true);
#endif
    QCoreApplication::setAttribute(Qt::AA_DisableShaderDiskCache, true);

    // In Qt6, QImageReader has an allocation limit to prevent large memory allocations.
    // However in Qt5 this doesn't exist, and can easily trigger in KisFileIconCreator while creating icons on large thumbnails.
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    QImageReader::setAllocationLimit(0);
#endif

#if defined(Q_OS_WIN) && defined(HAVE_HIGH_DPI_SCALE_FACTOR_ROUNDING_POLICY)
    // This rounding policy depends on a series of patches to Qt related to
    // https://bugreports.qt.io/browse/QTBUG-53022. These patches are applied
    // in ext_qt for WIndows (patches 0031-0036).
    //
    // The rounding policy can be set externally by setting the environment
    // variable `QT_SCALE_FACTOR_ROUNDING_POLICY` to one of the following:
    //   Round:            Round up for .5 and above.
    //   Ceil:             Always round up.
    //   Floor:            Always round down.
    //   RoundPreferFloor: Round up for .75 and above.
    //   PassThrough:      Don't round.
    //
    // The default is set to RoundPreferFloor for better behaviour than before,
    // but can be overridden by the above environment variable.
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(Qt::HighDpiScaleFactorRoundingPolicy::RoundPreferFloor);
#endif

#ifdef Q_OS_ANDROID
    const QString write_permission = "android.permission.WRITE_EXTERNAL_STORAGE";
    const QStringList permissions = { write_permission };
    const QtAndroid::PermissionResultMap resultHash =
            QtAndroid::requestPermissionsSync(QStringList(permissions));

    if (resultHash[write_permission] == QtAndroid::PermissionResult::Denied) {
        // TODO: show a dialog and graciously exit
        dbgKrita << "Permission denied by the user";
    }
    else {
        dbgKrita << "Permission granted";
    }

    KisAndroidCrashHandler::handler_init();

    qputenv("FONTCONFIG_PATH",
            QFile::encodeName(KoResourcePaths::getApplicationRoot()) + "/share/etc/fonts/");
    qputenv("XDG_CACHE_HOME",
            QFile::encodeName(QStandardPaths::writableLocation(QStandardPaths::CacheLocation)));
#endif

/**
 * MLT installation notes.
 *
 * On Linux and Android MLT is installed into a versioned
 * location, i.e. 'mlt-7'. On Windows and MacOS into a non-versioned
 * one, i.e. 'mlt'.
 *
 * On Windows and MacOS MLT uses detects all the paths via the relative
 * path against the currently running executable, so we don't have to
 * configure anything special for these platforms.
 *
 * On Linux and Android MLT does not have such detection, so we should
 * configure environment variables manually and instruct MLT where to
 * look for plugins, profiles and presets. Otherwise MLT will look for
 * plugins from the **build environment** location.
 */
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    // APPIMAGE SOUND ADDITIONS
    // MLT needs a few environment variables set to properly function in an appimage context.
    // The following code should be configured to **only** run when we detect that Krita is being
    // run within an appimage. Checking for the presence of an APPDIR path env variable seems to be
    // enough to filter out this step for non-appimage krita builds.
    const bool isInAppimage = qEnvironmentVariableIsSet("APPIMAGE");
    if (isInAppimage) {
        QString appimageMountDir = qgetenv("APPDIR");

        {   // MLT
            //Plugins Path is where mlt should expect to find its plugin libraries.
            const QString mltLibs = "/usr/lib/mlt-7";
            const QString mltData = "/usr/share/mlt-7";

            qputenv("MLT_ROOT_DIR", (appimageMountDir + "/usr").toUtf8());
            qputenv("MLT_REPOSITORY", (appimageMountDir + mltLibs).toUtf8());
            qputenv("MLT_DATA", (appimageMountDir + mltData).toUtf8());
            qputenv("MLT_PROFILES_PATH", (appimageMountDir + mltData + "/profiles").toUtf8());
            qputenv("MLT_PRESETS_PATH", (appimageMountDir + mltData + "/presets").toUtf8());
        }

        {
            /**
             * Since we package our own fontconfig into AppImage we should explicitly add
             * system configuration file into the search list. Otherwise it will not be found.
             *
             * Please note that FONTCONFIG_PATH should be set **before** we create our first
             * instance of QApplication for openGL probing, because it will make fontconfig
             * to be loaded before this environment variable set.
             */
            if (qgetenv("FONTCONFIG_PATH").isEmpty()) {
                const QString defaultFontsConfig = "/etc/fonts/fonts.conf";
                const QFileInfo info(defaultFontsConfig);
                if (info.exists()) {
                    qputenv("FONTCONFIG_PATH", QFile::encodeName(QDir::toNativeSeparators(info.absolutePath())));
                }
            }
        }
    }
#endif

    const QDir configPath(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation));
    QSettings kritarc(configPath.absoluteFilePath("imagic-studiodisplayrc"), QSettings::IniFormat);

#ifdef Q_OS_WIN
    // imagic studio: learn how far the previous launch got and choose the
    // graphics mode before any renderer is probed. Must run before the
    // renderer preference below is read, because it may rewrite it.
    const imagicStartup::Decision startupDecision = imagicStartup::decide(kritarc, firstInstance);
    QString startupGraphicsNote;
#endif

    // KFI18N is broken on Android. See kswitchlanguagedialog_p.cpp for details.
    // If/when removing this, also remove the matching logic from there!
#ifdef Q_OS_ANDROID
    static constexpr bool ALLOW_FALLBACK_LANGUAGES = false;
#else
    static constexpr bool ALLOW_FALLBACK_LANGUAGES = true;
#endif

    QString root;
    QString language;
    {
        // Create a temporary application to get the root
        QCoreApplication app(argc, argv);
        Q_UNUSED(app);
        root = KoResourcePaths::getApplicationRoot();
        QSettings languageoverride(configPath.absoluteFilePath("klanguageoverridesrc"), QSettings::IniFormat);
        languageoverride.beginGroup("Language");
        language = languageoverride.value(qAppName(), "").toString();
    }

    bool enableOpenGLDebug = false;
    bool openGLDebugSynchronous = false;
    bool logUsage = true;
    {
        bool enableHighDpiScaling = kritarc.value("EnableHiDPI", true).toBool() || !qgetenv("KRITA_HIDPI").isEmpty();
        // The AA_(Enable|Disable)HighDpiScaling attributes no longer have an
        // effect on Qt6, high-DPI scaling is always enabled. To "disable" it,
        // we need to use an environment variable instead, but we'll only do
        // that if the user doesn't have it set yet to avoid clobberage.
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        if (!enableHighDpiScaling && !qEnvironmentVariableIsSet("QT_ENABLE_HIGHDPI_SCALING")) {
            qputenv("QT_ENABLE_HIGHDPI_SCALING", "0");
        }
#else
        if (enableHighDpiScaling) {
            QCoreApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
        }
#endif
#if defined(Q_OS_WIN) && defined(HAVE_HIGH_DPI_SCALE_FACTOR_ROUNDING_POLICY)
        if (kritarc.value("EnableHiDPIFractionalScaling", false).toBool()) {
            QGuiApplication::setHighDpiScaleFactorRoundingPolicy(Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
        }
#endif

#ifdef HAVE_X11
    if (!qEnvironmentVariableIsSet("QT_XCB_GL_INTEGRATION")) {
        if (KisConfig::preferXcbEglProvider(&kritarc)) {
            qputenv("QT_XCB_GL_INTEGRATION", "xcb_egl");
        }
    }
#endif

if (!qEnvironmentVariableIsEmpty("KRITA_OPENGL_DEBUG")) {
            enableOpenGLDebug = true;
        } else {
            enableOpenGLDebug = kritarc.value("EnableOpenGLDebug", false).toBool();
        }
        if (enableOpenGLDebug && (qgetenv("KRITA_OPENGL_DEBUG") == "sync" || kritarc.value("OpenGLDebugSynchronous", false).toBool())) {
            openGLDebugSynchronous = true;
        }

        KisConfig::RootSurfaceFormat rootSurfaceFormat = KisConfig::rootSurfaceFormat(&kritarc);
        KisOpenGL::OpenGLRenderer preferredRenderer = KisOpenGL::RendererAuto;

        logUsage = kritarc.value("LogUsage", true).toBool();

#ifdef Q_OS_WIN
        const QString preferredRendererString = kritarc.value("OpenGLRenderer", "angle").toString();
#else
        const QString preferredRendererString = kritarc.value("OpenGLRenderer", "auto").toString();
#endif
        preferredRenderer = KisOpenGL::convertConfigToOpenGLRenderer(preferredRendererString);

        const KisConfig::CanvasSurfaceBitDepthMode bitDepthMode =
            KisConfig::canvasSurfaceBitDepthMode(&kritarc);

        KisOpenGL::RendererConfig config;
        bool configChosen = false;

#ifdef Q_OS_WIN
        // imagic studio: the full upstream probe creates contexts on every
        // renderer, including the desktop OpenGL driver. Some Intel laptop
        // drivers crash the process right there, before any window exists.
        // With an Intel-only GPU (where upstream picks ANGLE anyway) or in
        // a safe graphics level, probe only the ANGLE config we will use.
        imagicStartup::setStage(kritarc, imagicStartup::StageGlProbe);
        imagicStartup::maybeTestCrash("gl_probe", startupDecision.safeLevel);

        QString adapters;
        const bool intelOnly = imagicStartup::onlyIntelGpu(&adapters);
        const bool rendererIsDefault = preferredRendererString == QLatin1String("angle") ||
                                       preferredRendererString == QLatin1String("auto");

        if (startupDecision.safeLevel >= 2) {
            configChosen = KisOpenGL::selectAngleSurfaceConfig(true, enableOpenGLDebug, &config);
            if (!configChosen && startupDecision.safeLevel >= 3) {
                // Canvas is QPainter at this level; keep Qt on ANGLE WARP
                // even unprobed so it never falls back to desktop OpenGL.
                configChosen = true;
            }
        } else if (startupDecision.safeLevel == 1 || (intelOnly && rendererIsDefault)) {
            configChosen = KisOpenGL::selectAngleSurfaceConfig(false, enableOpenGLDebug, &config);
            if (!configChosen) {
                configChosen = KisOpenGL::selectAngleSurfaceConfig(true, enableOpenGLDebug, &config);
            }
        }

        startupGraphicsNote = QStringLiteral("imagic studio startup: adapters [%1], intel-only %2, safe graphics level %3, previous stage '%4', relaunch %5, graphics path %6")
                                  .arg(adapters)
                                  .arg(QLatin1String(intelOnly ? "yes" : "no"))
                                  .arg(startupDecision.safeLevel)
                                  .arg(startupDecision.previousStage)
                                  .arg(imagicStartup::envInt(L"IMAGIC_STUDIO_RELAUNCH"))
                                  .arg(QLatin1String(configChosen ? (config.angleRenderer == KisOpenGL::AngleRendererD3d11Warp ? "ANGLE WARP only" : "ANGLE D3D11 only")
                                                                   : "full upstream probe"));
#endif

        if (!configChosen) {
            config = KisOpenGL::selectSurfaceConfig(preferredRenderer, rootSurfaceFormat, bitDepthMode, enableOpenGLDebug);
        }

#ifdef Q_OS_WIN
        imagicStartup::g_desktopGL = config.rendererId() == KisOpenGL::RendererDesktopGL;
#endif
        KisOpenGL::setDefaultSurfaceConfig(config);
        KisOpenGL::setDebugSynchronous(openGLDebugSynchronous);

#if defined Q_OS_WIN || defined Q_OS_MACOS
    qputenv("QT_WIDGETS_RHI", "1");
    qputenv("QT_WIDGETS_RHI_BACKEND", "opengl");
    qputenv("QSG_RHI_BACKEND", "opengl");
#endif

#if defined Q_OS_WIN && QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    if (config.rendererId() == KisOpenGL::RendererOpenGLES) {
        /**
         * Activate anti-flickering workarounds in Qt for ANGLE backend.
         * They should **not** be activated for openGL backend, because
         * it may cause flickering :)
         */
        if (!qEnvironmentVariableIsSet("QT_USE_PREMATURE_RESIZE_EVENTS")) {
            qInfo() << "INFO: activating QT_USE_PREMATURE_RESIZE_EVENTS...";
            qputenv("QT_USE_PREMATURE_RESIZE_EVENTS", "1");
        }
        if (!qEnvironmentVariableIsSet("QT_ANGLE_MANUALLY_UPDATE_SURFACE_SIZE")) {
            qInfo() << "INFO: activating QT_ANGLE_MANUALLY_UPDATE_SURFACE_SIZE...";
            qputenv("QT_ANGLE_MANUALLY_UPDATE_SURFACE_SIZE", "1");
        }
        if (!qEnvironmentVariableIsSet("QT_PREFILL_RHI_SURFACE")) {
            qInfo() << "INFO: activating QT_PREFILL_RHI_SURFACE...";
            qputenv("QT_PREFILL_RHI_SURFACE", "1");
        }
    }
#endif

#if defined Q_OS_WIN
    /**
     * Disabling accessibility at the runtime is currently available on Windows only
     */
    if (!qEnvironmentVariableIsSet("QT_DISABLE_ACCESSIBILITY")) {
        if (kritarc.value("DisableAccessibilityInQt", false).toBool()) {
            qInfo() << "INFO: activating QT_DISABLE_ACCESSIBILITY via kritadisplayrc...";
            qputenv("QT_DISABLE_ACCESSIBILITY", "1");
        }
    } else {
        if (qEnvironmentVariableIntValue("QT_DISABLE_ACCESSIBILITY")) {
            qInfo() << "INFO: QT_DISABLE_ACCESSIBILITY is activated via environment...";
        }
    }
#endif

#if KRITA_QT_HAS_UPDATE_COMPRESSION_PATCH
    if (!qEnvironmentVariableIsSet("QT_BACKING_STORE_USE_FAST_QIMAGE_TRANSFER")) {
        qputenv("QT_BACKING_STORE_USE_FAST_QIMAGE_TRANSFER", "1");
    }

    if (!qEnvironmentVariableIsSet("QT_FRAME_RATE_OVERRIDE")) {
        KisImageConfig cfg(true);
        if (!cfg.detectFpsLimit()) {
            qputenv("QT_FRAME_RATE_OVERRIDE", QString::number(cfg.fpsLimit()).toLatin1());
        }
    }
#endif

#ifdef Q_OS_WIN
        // HACK: https://bugs.kde.org/show_bug.cgi?id=390651
        resetRotation();
#endif
    }

    if (logUsage) {
        KisUsageLogger::initialize();
    }


#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    {
        QByteArray originalXdgDataDirs = qgetenv("XDG_DATA_DIRS");
        if (originalXdgDataDirs.isEmpty()) {
            // We don't want to completely override the default
            originalXdgDataDirs = "/usr/local/share/:/usr/share/";
        }

        // NOTE: This line helps also fontconfig have a user-accessible location on Android (see the commit).
        qputenv("XDG_DATA_DIRS", QString(QFile::encodeName(root + "share") + ":" + originalXdgDataDirs).toUtf8());
    }
#elif defined(Q_OS_HAIKU)
	qputenv("KRITA_PLUGIN_PATH", QString(QFile::encodeName(root + "lib")).toUtf8());
    qputenv("XDG_DATA_DIRS", QString(QFile::encodeName(root + "share") + ":" + qgetenv("XDG_DATA_DIRS")).toUtf8());
#else
    qputenv("XDG_DATA_DIRS", QFile::encodeName(QDir(root + "share").absolutePath()));
#endif

    dbgKrita << "Setting XDG_DATA_DIRS" << qgetenv("XDG_DATA_DIRS");

    // Now that the paths are set, set the language. First check the override from the language
    // selection dialog.

    dbgLocale << "Override language:" << language;
    bool rightToLeft = false;
    if (!language.isEmpty()) {
        QStringList languageList = language.split(QStringLiteral(":"));
        const QString &firstLanguage = languageList.constFirst();
        if (ALLOW_FALLBACK_LANGUAGES) {
            KLocalizedString::setLanguages(languageList);
        } else {
            KLocalizedString::setLanguages(QStringList() << firstLanguage);
        }

        // And override Qt's locale, too
        QLocale locale(firstLanguage);
        QLocale::setDefault(locale);
#ifdef Q_OS_MAC
        // prevents python >=3.7 nl_langinfo(CODESET) fail bug 417312.
        qputenv("LANG", (locale.name() + ".UTF-8").toLocal8Bit());
#else
        qputenv("LANG", locale.name().toLocal8Bit());
#endif

        const QStringList rtlLanguages = QStringList()
                << "ar" << "dv" << "he" << "ha" << "ku" << "fa" << "ps" << "ur" << "yi";

        if (rtlLanguages.contains(firstLanguage)) {
            rightToLeft = true;
        }
    }
    else {
        dbgLocale << "Qt UI languages:" << QLocale::system().uiLanguages() << qgetenv("LANG");

        // And if there isn't one, check the one set by the system.
        QLocale locale = QLocale::system();

#ifdef Q_OS_ANDROID
        // QLocale::uiLanguages() fails on Android, so if the fallback locale is being
        // used we, try to fetch the device's default locale.
        if (locale.name() == QLocale::c().name()) {
            QAndroidJniObject localeJniObj = QAndroidJniObject::callStaticObjectMethod(
                "java/util/Locale", "getDefault", "()Ljava/util/Locale;");

            if (localeJniObj.isValid()) {
                QAndroidJniObject tag = localeJniObj.callObjectMethod("toLanguageTag",
                                                                      "()Ljava/lang/String;");
                if (tag.isValid()) {
                    locale = QLocale(tag.toString());
                }
            }
        }
#endif
        if (locale.name() != QStringLiteral("en")) {
            QStringList uiLanguages = locale.uiLanguages();
            for (QString &uiLanguage : uiLanguages) {

                // This list of language codes that can have a specifier should
                // be extended whenever we have translations that need it; right
                // now, only en, pt, zh are in this situation.

                if (uiLanguage.startsWith("en") || uiLanguage.startsWith("pt")) {
                    uiLanguage.replace(QChar('-'), QChar('_'));
                }
                else if (uiLanguage.startsWith("zh-Hant") || uiLanguage.startsWith("zh-TW")) {
                    uiLanguage = "zh_TW";
                }
                else if (uiLanguage.startsWith("zh-Hans") || uiLanguage.startsWith("zh-CN")) {
                    uiLanguage = "zh_CN";
                }
            }

            if (!uiLanguages.empty()) {
                QString envLanguage = uiLanguages.first();
                envLanguage.replace(QChar('-'), QChar('_'));

                for (int i = 0; i < uiLanguages.size(); i++) {
                    QString uiLanguage = uiLanguages[i];
                    // Strip the country code
                    int idx = uiLanguage.indexOf(QChar('-'));

                    if (idx != -1) {
                        uiLanguage = uiLanguage.left(idx);
                        uiLanguages.replace(i, uiLanguage);
                    }
                }
                dbgLocale << "Converted ui languages:" << uiLanguages;
#ifdef Q_OS_MAC
                // See https://bugs.kde.org/show_bug.cgi?id=396370
                KLocalizedString::setLanguages(QStringList() << uiLanguages.first());
                qputenv("LANG", (envLanguage + ".UTF-8").toLocal8Bit());
                qputenv("LANGUAGE", (envLanguage + ".UTF-8").toLocal8Bit());
#else
                if (ALLOW_FALLBACK_LANGUAGES) {
                    KLocalizedString::setLanguages(QStringList() << uiLanguages.first());
                } else {
                    KLocalizedString::setLanguages(QStringList() << uiLanguages);
                }
                qputenv("LANG", envLanguage.toLocal8Bit());
                qputenv("LANGUAGE", envLanguage.toLocal8Bit());
#endif
            }
        }
    }

    KisUsageLogger::writeLocaleSysInfo();

#if defined Q_OS_WIN && QT_VERSION < QT_VERSION_CHECK(6, 0, 0) && defined QT5_HAS_WINTAB_SWITCH
    const bool forceWinTab = !KisConfig::useWin8PointerInputNoApp(&kritarc);
    QCoreApplication::setAttribute(Qt::AA_MSWindowsUseWinTabAPI, forceWinTab);

    if (qEnvironmentVariableIsEmpty("QT_WINTAB_DESKTOP_RECT") &&
        qEnvironmentVariableIsEmpty("QT_IGNORE_WINTAB_MAPPING")) {

        QRect customTabletRect;
        KisDlgCustomTabletResolution::Mode tabletMode =
            KisDlgCustomTabletResolution::getTabletMode(&customTabletRect);
        KisDlgCustomTabletResolution::applyConfiguration(tabletMode, customTabletRect);
    }
#endif

#ifdef Q_OS_WIN
    imagicStartup::setStage(kritarc, imagicStartup::StageAppInit);
    imagicStartup::maybeTestCrash("app_init", startupDecision.safeLevel);
#endif

    // first create the application so we can create a pixmap
    KisApplication app(key, argc, argv);

#if defined Q_OS_WIN && QT_VERSION > QT_VERSION_CHECK(6, 0, 0)
    const bool forceWinTab = !KisConfig::useWin8PointerInputNoApp(&kritarc);
    using QWindowsApplication = QNativeInterface::Private::QWindowsApplication;
    if (auto nativeWindowsApp = dynamic_cast<QWindowsApplication *>(QGuiApplicationPrivate::platformIntegration())) {
        nativeWindowsApp->setWinTabEnabled(forceWinTab);
    }
#endif


    installTranslators(app);

    KisUsageLogger::writeHeader();
#ifdef Q_OS_WIN
    KisUsageLogger::log(startupGraphicsNote);
#endif
    KisOpenGL::initialize();

#ifdef HAVE_SET_HAS_BORDER_IN_FULL_SCREEN_DEFAULT
    if (QCoreApplication::testAttribute(Qt::AA_UseDesktopOpenGL)) {
        QWindowsWindowFunctions::setHasBorderInFullScreenDefault(true);
    }
#endif


    if (!language.isEmpty()) {
        if (rightToLeft) {
            KisApplication::setLayoutDirection(Qt::RightToLeft);
        }
        else {
            KisApplication::setLayoutDirection(Qt::LeftToRight);
        }
    }
#ifdef Q_OS_ANDROID
    KisApplication::setAttribute(Qt::AA_DontUseNativeMenuBar);
#endif

#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0) || defined Q_OS_WIN || defined Q_OS_MACOS
    /**
     * In Qt5 version of Krita we used to patch ki18n to look for translations
     * in QStandardPaths::AppLocalDataLocation and then manually move them
     * into this location in the AppImage creation script. It meant that
     * translations wouldn't work for undeployed builds, e.g. the one in
     * the docker, where the translations were automatically installed
     * into the default location, i.e. krita.appdir/usr/share/locale.
     *
     * In Qt6 we dropped this patch over ki18n and it now searches
     * translations in the correct location, i.e.
     * in QStandardPaths::GenericDataLocation.
     *
     * On MacOS and Windows we should still be able to fetch translations
     * without deploying the entire package
     */
    KLocalizedString::addDomainLocaleDir("krita", QDir(root + "share/locale").absolutePath());
#endif

    KLocalizedString::setApplicationDomain("krita");

    dbgLocale << "Available translations" << KLocalizedString::availableApplicationTranslations();
    dbgLocale << "Available domain translations" << KLocalizedString::availableDomainTranslations("krita");

    /// Initialize application info, it will be used by both, Qt and
    /// DrKonqi of the host system
    // imagic studio identity: the component name drives QStandardPaths
    // folders (%APPDATA%\imagic-studio) and the main config file
    // (imagic-studiorc), so imagic studio never reads or writes Krita's.
    KAboutData aboutData(QStringLiteral("imagic-studio"),
                            QStringLiteral("imagic studio"),
                            KritaVersionWrapper::versionString(true),
                            i18n("imagic studio, based on Krita, is a full-featured digital art studio"),
                            KAboutLicense::GPL,
                            i18nc("@info:credit", "© 1999–2026 The Krita Developers"));
    aboutData.setHomepage(QStringLiteral("https://imagic.ink"));
    aboutData.setOrganizationDomain("krita.org");

    // this call sets corresponding fields of QApplication as well
    KAboutData::setApplicationData(aboutData);

    // Note: Qt docs suggest we set organization name, but if we do, we get resource
    // paths of the form of krita/krita, which is weird.
    KIS_SAFE_ASSERT_RECOVER(app.organizationName().isEmpty()) {
        app.setOrganizationName("");
    }

#ifdef Q_OS_WIN
    QDir appdir(KoResourcePaths::getApplicationRoot());
    QString path = qgetenv("PATH");
    qputenv("PATH",
            QFile::encodeName(
                QDir::toNativeSeparators(appdir.absolutePath() + "/bin") + ";" +
                QDir::toNativeSeparators(appdir.absolutePath() + "/lib") + ";" +
                QDir::toNativeSeparators(appdir.absolutePath()) + ";" +
                path)
            );

    dbgKrita << "PATH" << qgetenv("PATH");
#endif

    if (KisApplication::applicationDirPath().contains(KRITA_BUILD_DIR)) {
        qFatal("FATAL: You're trying to run krita from the build location. You can only run Krita from the installation location.");
    }

#if defined HAVE_KCRASH
    KCrash::initialize();
#elif defined USE_DRMINGW
    tryInitDrMingw();
    imagicStartup::reinstallCrashFilter();
#endif
#if defined Q_OS_ANDROID
    // because we need qApp
    qputenv("MLT_REPOSITORY", QFile::encodeName(qApp->applicationDirPath()));

    QString loc;
    if (QStandardPaths::standardLocations(QStandardPaths::HomeLocation).size() > 1) {
        loc = QStandardPaths::standardLocations(QStandardPaths::HomeLocation)[1];
    } else {
        loc = QStandardPaths::standardLocations(QStandardPaths::HomeLocation)[0];
    }
    qputenv("MLT_DATA", QFile::encodeName(loc + "/share/mlt-7/"));
    qputenv("MLT_ROOT_DIR", QFile::encodeName(loc));
    qputenv("MLT_PROFILES_PATH", QFile::encodeName(loc + "/share/mlt-7/profiles/"));
    qputenv("MLT_PRESETS_PATH", QFile::encodeName(loc + "/share/mlt-7/presets/"));
    qputenv("MLT_PLUGIN_FILTER_STRING", "lib_mltplugin_");
#endif
    KisApplicationArguments args(app);

#ifdef Q_OS_WIN
    if (!batchProcess) {
        if (!firstInstance) {
            // Let the running imagic studio bring its window to the front.
            AllowSetForegroundWindow(ASFW_ANY);
            // It may be busy (first start, a big raw file), so wait for its
            // answer: sending twice would open the files twice. This returns
            // at once if it ends meanwhile, or if it cannot be reached yet.
            const int oneDay = 24 * 60 * 60 * 1000;
            while (app.isRunning()) {
                if (app.sendMessage(args.serialize().toBase64(), oneDay)) {
                    return 0;
                }
                if (imagicStartup::otherInstanceEnded()) break;
            }
            imagicStartup::restartAsFirstInstance();
        }
        // A previous instance may still hold the lock while it winds down.
        for (int i = 0; i < 240 && app.isRunning(); ++i) {
            Sleep(250);
        }
        if (imagicStartup::g_instanceReady) SetEvent(imagicStartup::g_instanceReady);
    }
#endif

    if (app.isRunning()) {
        // only pass arguments to main instance if they are not for batch processing
        // any batch processing would be done in this separate instance
        const bool batchRun = args.exportAs() || args.exportSequence();

        if (!batchRun) {
#ifdef Q_OS_WIN
            // Let the running imagic studio bring its window to the front.
            AllowSetForegroundWindow(ASFW_ANY);
#endif
            if (app.sendMessage(args.serialize().toBase64())) {
#ifdef Q_OS_WIN
                imagicStartup::setStage(kritarc, imagicStartup::StageDone);
#endif
                return 0;
            }
        }
    }
#ifdef Q_OS_MACOS
    // HACK: Sandboxed macOS cannot use QSharedMemory on Qt<6
    else if (KisMacosEntitlements().sandbox()) {
        if(iskritaRunningActivate()) {
            return 0;
        }
    }
#endif

    if (!runningInKDE) {
        // Icons in menus are ugly and distracting
        KisApplication::setAttribute(Qt::AA_DontShowIconsInMenus);
    }
#if (QT_VERSION < QT_VERSION_CHECK(6, 0, 0))
    KisApplication::setAttribute(Qt::AA_DisableWindowContextHelpButton);
#endif
    app.installEventFilter(KisQtWidgetsTweaker::instance());
    app.setDesktopFileName(QStringLiteral("org.kde.krita"));

    if (!args.noSplash()) {
        QWidget *splash = new KisSplashScreen();
        app.setSplashScreen(splash);
    }

#if defined Q_OS_WIN
    KisConfig cfg(false);
    QOperatingSystemVersion osVersion = QOperatingSystemVersion::current();
    if (osVersion.type() == QOperatingSystemVersion::Windows) {
        // TODO QT6: update minimum requirement
        if (osVersion.majorVersion() < QOperatingSystemVersion::Windows7.majorVersion()) {
            if (cfg.readEntry("WarnedAboutUnsupportedWindows", false)) {
                QMessageBox::information(nullptr,
                                         i18nc("@title:window", "Krita: Warning"),
                                         i18n("You are running an unsupported version of Windows: %1.\n"
                                              "This is not recommended. Do not report any bugs.\n"
                                              "Please update to a supported version of Windows: Windows 7, 8, 8.1 or 10.", osVersion.name()));
                cfg.writeEntry("WarnedAboutUnsupportedWindows", true);

            }
        }
    }

#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0) && defined QT5_HAS_WINTAB_SWITCH
    // Check if WinTab/WinInk has actually activated
    const bool useWinInkAPI = !KisApplication::testAttribute(Qt::AA_MSWindowsUseWinTabAPI);

    if (useWinInkAPI != cfg.useWin8PointerInput()) {
        KisUsageLogger::log("WARNING: WinTab tablet protocol is not supported on this device. Switching to WinInk...");

        cfg.setUseWin8PointerInput(useWinInkAPI);
        cfg.setUseRightMiddleTabletButtonWorkaround(true);
    }
#endif
#endif
    KisApplication::setAttribute(Qt::AA_CompressHighFrequencyEvents, false);

    // Set up remote arguments.
    QObject::connect(&app, &KisApplication::messageReceived,
                     &app, &KisApplication::remoteArguments);

    // Hardware information
    KisUsageLogger::writeSysInfo("\nHardware Information\n");
    KisUsageLogger::writeSysInfo(QString("  GPU Acceleration: %1").arg(kritarc.value("OpenGLRenderer", "auto").toString()));
    KisUsageLogger::writeSysInfo(QString("  Memory: %1 Mb").arg(KisImageConfig::totalRAM()));
    KisUsageLogger::writeSysInfo(QString("  Number of Cores: %1").arg(QThread::idealThreadCount()));
    KisUsageLogger::writeSysInfo(QString("  Swap Location: %1").arg(KisImageConfig(true).swapDir()));
    KisUsageLogger::writeSysInfo(
        QString("  Built for: %1")
            .arg(KisSupportedArchitectures::baseArchName()));
    KisUsageLogger::writeSysInfo(
        QString("  Base instruction set: %1")
            .arg(KisSupportedArchitectures::bestArchName()));
    KisUsageLogger::writeSysInfo(
        QString("  Supported instruction sets: %1")
            .arg(KisSupportedArchitectures::supportedInstructionSets()));
    KisUsageLogger::writeSysInfo("");

    KisConfig(true).logImportantSettings();

    KisApplication::setFont(KisUiFont::normalFont());

    if (!app.start(args)) {
        KisUsageLogger::log("Could not start Krita Application");
#ifdef Q_OS_WIN
        // imagic studio: never exit without telling the user why.
        imagicStartup::setStage(kritarc, imagicStartup::StageDone);
        QMessageBox::critical(nullptr,
                              QStringLiteral("imagic studio"),
                              QStringLiteral("imagic studio could not finish starting.\n\n"
                                             "Please email snap@imagic.ink and attach imagic-studio.log from this folder:\n%1")
                                  .arg(QDir::toNativeSeparators(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation))));
#endif
        return 1;
    }

#ifdef Q_OS_WIN
    imagicStartup::setStage(kritarc, imagicStartup::StageWindow);
    imagicStartup::maybeTestCrash("window", startupDecision.safeLevel);
    // Count the start as good once the window has been up for a few seconds
    // (first paint and plugin loading happen in that window of time).
    QTimer::singleShot(3000, &app, [&kritarc, safeLevel = startupDecision.safeLevel]() {
        imagicStartup::setStage(kritarc, imagicStartup::StageRunning);
        imagicStartup::maybeTestCrash("running_gpu", safeLevel);
        SetEnvironmentVariableW(L"IMAGIC_STUDIO_RELAUNCH", nullptr);
        KisUsageLogger::log(QStringLiteral("imagic studio startup: main window is up"));
    });
    if (startupDecision.recovered) {
        const int level = startupDecision.safeLevel;
        const bool graphicsCrash = startupDecision.graphicsCrash;
        QTimer::singleShot(500, &app, [level, graphicsCrash]() {
            KisMainWindow *mw = KisPart::instance()->currentMainwindow();
            QMessageBox::information(mw,
                                     QStringLiteral("imagic studio"),
                                     QStringLiteral("%2 so it is now using a safer graphics mode (level %1 of 3).\n\n"
                                                    "Everything works, but the canvas may feel slower. Installing the latest graphics driver for your PC usually fixes the cause. "
                                                    "imagic studio tries the normal graphics mode again by itself after a few uses. To switch back now, open Settings > Configure Krita > Display, "
                                                    "turn on Canvas Graphics Acceleration, set Preferred Renderer to Auto and restart.")
                                         .arg(level)
                                         .arg(graphicsCrash ? QStringLiteral("imagic studio closed because of a graphics problem last time,")
                                                            : QStringLiteral("imagic studio did not finish starting last time,")));
        });
    }
#endif

    int state = KisApplication::exec();

#ifdef Q_OS_WIN
    // From here on nobody answers messages: new launches wait for the mutex.
    if (imagicStartup::g_instanceReady) ResetEvent(imagicStartup::g_instanceReady);
    imagicStartup::countCleanRun(kritarc);
    imagicStartup::setStage(kritarc, imagicStartup::StageDone);
#endif

    {
        QSettings kritarc(configPath.absoluteFilePath("imagic-studiodisplayrc"), QSettings::IniFormat);
        kritarc.setValue("canvasState", "OPENGL_SUCCESS");
    }

    if (logUsage) {
        KisUsageLogger::close();
    }

    KisPart::instance()->unloadPlaybackEngine();

#ifdef Q_OS_HAIKU
	kill(::getpid(), SIGKILL);
#endif

    return state;
}

namespace
{

void removeInstalledTranslators(KisApplication &app)
{
    // HACK: We try to remove all the translators installed by ECMQmLoader.
    // The reason is that it always load translations for the system locale
    // which interferes with our effort to handle override languages. Since
    // `en_US` (or `en`) strings are defined in code, the QTranslator doesn't
    // actually handle translations for them, so even if we try to install
    // a QTranslator loaded from `en`, the strings always get translated by
    // the system language QTranslator that ECMQmLoader installed instead
    // of the English one.

    // ECMQmLoader creates all QTranslator's parented to the active QApp.
    QList<QTranslator *> translators = app.findChildren<QTranslator *>(QString(), Qt::FindDirectChildrenOnly);
    Q_FOREACH(const auto &translator, translators) {
        KisApplication::removeTranslator(translator);
    }
    dbgLocale << "Removed" << translators.size() << "QTranslator's";
}

void installPythonPluginUITranslator(KisApplication &app)
{
    // Install a KLocalizedTranslator, so that when the bundled Python plugins
    // load their UI files using uic.loadUi() it can be translated.
    // These UI files must specify "pykrita_plugin_ui" as their class names.
    KLocalizedTranslator *translator = new KLocalizedTranslator(&app);
    translator->setObjectName(QStringLiteral("KLocalizedTranslator.pykrita_plugin_ui"));
    translator->setTranslationDomain(QStringLiteral("krita"));
    translator->addContextToMonitor(QStringLiteral("pykrita_plugin_ui"));
    KisApplication::installTranslator(translator);
}

void installQtTranslations(KisApplication &app)
{
    const QStringList qtCatalogs = {
        QStringLiteral("qt_"),
        QStringLiteral("qtbase_"),
        QStringLiteral("qtdeclarative_"),
    };
    // A list of locale to add, note that the last added one has the
    // highest precedence.
    QList<QLocale> localeList;
    // We always use English as the final fallback.
    localeList.append(QLocale(QLocale::English));
    QLocale defaultLocale;
    if (defaultLocale.language() != QLocale::English) {
        localeList.append(defaultLocale);
    }

#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    QString translationsPath = QLibraryInfo::location(QLibraryInfo::TranslationsPath);
#else
    QString translationsPath = QLibraryInfo::path(QLibraryInfo::TranslationsPath);
#endif
    dbgLocale << "Qt translations path:" << translationsPath;

    Q_FOREACH(const auto &localeToLoad, localeList) {
        Q_FOREACH(const auto &catalog, qtCatalogs) {
            QTranslator *translator = new QTranslator(&app);
            if (translator->load(localeToLoad, catalog, QString(), translationsPath)) {
                dbgLocale << "Loaded Qt translations for" << localeToLoad << catalog;
                translator->setObjectName(QStringLiteral("QTranslator.%1.%2").arg(localeToLoad.name(), catalog));
                KisApplication::installTranslator(translator);
            } else {
                delete translator;
            }
        }
    }
}

void installEcmTranslations(KisApplication &app)
{
    // Load translations created using the ECMPoQmTools module.
    // This function is based on the code in:
    // https://invent.kde.org/frameworks/extra-cmake-modules/-/blob/master/modules/ECMQmLoader.cpp.in
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    const QString catalogVersion = "5";
#else
    const QString catalogVersion = "6";
#endif
    QStringList ecmCatalogs = {
        QStringLiteral("kcompletion%1_qt").arg(catalogVersion),
        QStringLiteral("kconfig%1_qt").arg(catalogVersion),
        QStringLiteral("kcoreaddons%1_qt").arg(catalogVersion),
        QStringLiteral("kitemviews%1_qt").arg(catalogVersion),
        QStringLiteral("kwidgetsaddons%1_qt").arg(catalogVersion),
        QStringLiteral("kwindowsystem%1_qt").arg(catalogVersion),
        QStringLiteral("seexpr2_qt"),
    };

    QStringList ki18nLangs = KLocalizedString::languages();
    const QString langEn = QStringLiteral("en");
    // Replace "en_US" with "en" because that's what we have in the locale dir.
    int indexOfEnUs = ki18nLangs.indexOf(QStringLiteral("en_US"));
    if (indexOfEnUs != -1) {
        ki18nLangs[indexOfEnUs] = langEn;
    }
    // We need to have "en" to the end of the list, because we explicitly
    // removed the "en" translators added by ECMQmLoader.
    // If "en" is already on the list, we truncate the ones after, because
    // "en" is the catch-all fallback that has the strings in code.
    int indexOfEn = ki18nLangs.indexOf(langEn);
    if (indexOfEn != -1) {
        for (int i = ki18nLangs.size() - indexOfEn - 1; i > 0; i--) {
            ki18nLangs.removeLast();
        }
    } else {
        ki18nLangs.append(langEn);
    }

    // The last added one has the highest precedence, so we iterate the
    // list backwards.
    QStringListIterator langIter(ki18nLangs);
    langIter.toBack();

    while (langIter.hasPrevious()) {
        const QString &localeDirName = langIter.previous();
        Q_FOREACH(const auto &catalog, ecmCatalogs) {
            QString subPath = QStringLiteral("locale/") % localeDirName % QStringLiteral("/LC_MESSAGES/") % catalog % QStringLiteral(".qm");
#if defined(Q_OS_ANDROID)
            const QString fullPath = QStringLiteral("assets:/") + subPath;
#else
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
            const QString root = QLibraryInfo::location(QLibraryInfo::PrefixPath);
#else
            const QString root = QLibraryInfo::path(QLibraryInfo::PrefixPath);
#endif

            // Our patched k18n uses AppDataLocation (for AppImage). Not using
            // KoResourcePaths::getAppDataLocation is correct here, because we
            // need to look into the installation folder, not the configured appdata
            // folder.
            QString fullPath = QStandardPaths::locate(QStandardPaths::AppDataLocation, subPath);

            if (fullPath.isEmpty()) {
                // ... but distro builds probably still use GenericDataLocation,
                // so check that too.
                fullPath = QStandardPaths::locate(QStandardPaths::GenericDataLocation, subPath);
            }

            if (fullPath.isEmpty()) {
                // And, failing all, use the deps install folder
                fullPath = root + "/share/" + subPath;
            }
#endif
            if (!QFile::exists(fullPath)) {
                continue;
            }

            QTranslator *translator = new QTranslator(&app);
            if (translator->load(fullPath)) {
                dbgLocale << "Loaded ECM translations for" << localeDirName << catalog;
                translator->setObjectName(QStringLiteral("QTranslator.%1.%2").arg(localeDirName, catalog));
                KisApplication::installTranslator(translator);
            } else {
                delete translator;
            }
        }
    }
}

void installTranslators(KisApplication &app)
{
    removeInstalledTranslators(app);
    installPythonPluginUITranslator(app);
    installQtTranslations(app);
    installEcmTranslations(app);
}

} // namespace
