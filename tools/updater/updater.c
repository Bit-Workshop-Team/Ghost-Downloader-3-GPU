/*
 * 独立更新器：等待主程序退出后，在后台完成补丁或全量更新，再替换安装目录并重启应用。
 * 用法：updater <appPID> <appDir> <appExe> [patchFile [version]]
 * 退出码：0 成功 · 1 补丁失败 · 2 目录替换失败 · 3 等待超时 · 4 启动失败 · 5 参数错误
 */


// NB 这是一点注释都不写啊。


#ifdef __linux__
    #define _GNU_SOURCE
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
    #define WIN32_LEAN_AND_MEAN
    #include <windows.h>
    #include <shellapi.h>
    #include <shlobj.h>
    #include <tlhelp32.h>
    #include <wchar.h>
    typedef wchar_t pchar;
    #define PFMT "%ls"
    #define wsnprintf(buf, n, ...) do { _snwprintf((buf), (n), __VA_ARGS__); (buf)[(n) - 1] = L'\0'; } while (0)
#else
    #include <dirent.h>
    #include <errno.h>
    #include <fcntl.h>
    #include <ftw.h>
    #include <pwd.h>
    #include <signal.h>
    #include <spawn.h>
    #include <sys/stat.h>
    #include <sys/wait.h>
    #include <unistd.h>
    extern char **environ;
    #ifdef __APPLE__
        #include <mach-o/dyld.h>
        #include <sysdir.h>
        #include <CoreFoundation/CoreFoundation.h>
        #include <Security/Authorization.h>
        #include <ServiceManagement/ServiceManagement.h>
    #endif
    typedef char pchar;
    #define PFMT "%s"
#endif

#define PATH_BUF 4096

enum {
    EXIT_OK           = 0,
    EXIT_PATCH_FAILED = 1,
    EXIT_RENAME_FAILED= 2,
    EXIT_WAIT_TIMEOUT = 3,
    EXIT_LAUNCH_FAILED= 4,
    EXIT_BAD_ARGS     = 5,
};

// 更新器在背景运行，没有界面可展示进度，日志是排查更新失败的主要依据。
static FILE *g_log;
#ifdef _WIN32
// Windows 还需把日志路径交给 hpatchz 子进程，让它把输出追加到同一个文件。
static wchar_t g_logPath[PATH_BUF];
#else
static char g_logPath[PATH_BUF];
#endif

static int hasDir(const pchar *dir);

/* 原地截掉最后一个路径分量，得到父目录；没有分隔符时返回空串。 */
static void toDirname(pchar *path) {
#ifdef _WIN32
    wchar_t *sep = wcsrchr(path, L'/');
    wchar_t *bsep = wcsrchr(path, L'\\');
    if (bsep && (!sep || bsep > sep)) sep = bsep;
    if (sep) *sep = L'\0';
    else     path[0] = L'\0';
#else
    char *sep = strrchr(path, '/');
    if (sep) *sep = '\0';
    else     path[0] = '\0';
#endif
}

/*
 * 打开追加日志。优先写应用旁已有的 GhostDownloader 数据目录（便携版）；
 * 否则写当前用户的数据目录，避免提权后的更新器把日志写进管理员账户。
 */
static void openLog(const pchar *exeDir) {
    if (g_log) {
        fclose(g_log);
        g_log = NULL;
    }
#ifdef _WIN32
    if (exeDir && exeDir[0]) {
        wsnprintf(g_logPath, PATH_BUF, L"%ls\\GhostDownloader", exeDir);
        if (hasDir(g_logPath)) {
            size_t dirLen = wcslen(g_logPath);
            wsnprintf(g_logPath + dirLen, PATH_BUF - dirLen, L"\\updater.log");
            g_log = _wfopen(g_logPath, L"a");
            return;
        }
    }

    // 安装版的程序目录受保护，日志固定放到 %LOCALAPPDATA%\GhostDownloader。
    wchar_t dir[MAX_PATH];
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, dir)))
        return;
    wsnprintf(g_logPath, PATH_BUF, L"%ls\\GhostDownloader", dir);
    CreateDirectoryW(g_logPath, NULL);
    size_t dirLen = wcslen(g_logPath);
    wsnprintf(g_logPath + dirLen, PATH_BUF - dirLen, L"\\updater.log");
    g_log = _wfopen(g_logPath, L"a");
#else
    if (exeDir && exeDir[0]) {
        snprintf(g_logPath, PATH_BUF, "%s/GhostDownloader", exeDir);
        if (hasDir(g_logPath)) {
            size_t dirLen = strlen(g_logPath);
            snprintf(g_logPath + dirLen, PATH_BUF - dirLen, "/updater.log");
            g_log = fopen(g_logPath, "a");
            return;
        }
    }

#ifdef __APPLE__
    // macOS 使用系统提供的用户 Application Support 目录。
    char rawPath[PATH_BUF];
    sysdir_search_path_enumeration_state state =
        sysdir_start_search_path_enumeration(
            SYSDIR_DIRECTORY_APPLICATION_SUPPORT,
            SYSDIR_DOMAIN_MASK_USER);
    sysdir_get_next_search_path_enumeration(state, rawPath);
    if (rawPath[0] == '\0') return;

    char dir[PATH_BUF];
    if (rawPath[0] == '~') {
        struct passwd pw, *result;
        char pwBuf[4096];
        if (getpwuid_r(getuid(), &pw, pwBuf, sizeof(pwBuf), &result) != 0
            || !result)
            return;
        snprintf(dir, sizeof(dir), "%s%s", result->pw_dir, rawPath + 1);
    } else {
        snprintf(dir, sizeof(dir), "%s", rawPath);
    }

    snprintf(g_logPath, PATH_BUF, "%s/GhostDownloader", dir);
    mkdir(g_logPath, 0755);
    size_t dirLen = strlen(g_logPath);
    snprintf(g_logPath + dirLen, PATH_BUF - dirLen, "/updater.log");
    g_log = fopen(g_logPath, "a");
#else
    // Linux 遵循 XDG 规范：优先 XDG_DATA_HOME，否则使用 ~/.local/share。
    const char *base = getenv("XDG_DATA_HOME");
    char dir[PATH_BUF];
    if (base && base[0] == '/') {
        snprintf(dir, sizeof(dir), "%s", base);
    } else {
        const char *home = getenv("HOME");
        if (!home || home[0] != '/') {
            struct passwd pw, *result;
            char pwBuf[4096];
            if (getpwuid_r(getuid(), &pw, pwBuf, sizeof(pwBuf), &result) != 0
                || !result)
                return;
            home = result->pw_dir;
        }
        snprintf(dir, sizeof(dir), "%s/.local/share", home);
    }

    mkdir(dir, 0755);
    snprintf(g_logPath, PATH_BUF, "%s/GhostDownloader", dir);
    mkdir(g_logPath, 0755);
    size_t dirLen = strlen(g_logPath);
    snprintf(g_logPath + dirLen, PATH_BUF - dirLen, "/updater.log");
    g_log = fopen(g_logPath, "a");
#endif
#endif
}

/* 逐行写时间戳并立即刷新，确保更新器被系统结束时最后一条进度也已落盘。 */
static void logMsg(const char *fmt, ...) {
    if (!g_log) return;

    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    if (t)
        fprintf(g_log, "%04d-%02d-%02d %02d:%02d:%02d ",
                t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
                t->tm_hour, t->tm_min, t->tm_sec);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);

    fputc('\n', g_log);
    fflush(g_log);
}

/* 搬移目录前释放日志句柄，否则打开中的 updater.log 也会锁住整个目录。 */
static void closeLog(void) {
    if (!g_log) return;
    fclose(g_log);
    g_log = NULL;
}

/* 查询当前更新器可执行文件所在目录，各平台获取自身路径的方式不同。 */
static void findExeDir(pchar *buf, size_t len) {
#ifdef _WIN32
    if (!GetModuleFileNameW(NULL, buf, (DWORD)len)) {
        buf[0] = L'\0';
        return;
    }
    buf[len - 1] = L'\0';
#elif defined(__APPLE__)
    uint32_t size = (uint32_t)len;
    if (_NSGetExecutablePath(buf, &size) != 0) {
        buf[0] = '\0';
        return;
    }
#else
    ssize_t n = readlink("/proc/self/exe", buf, len - 1);
    if (n > 0)
        buf[n] = '\0';
    else {
        buf[0] = '\0';
        return;
    }
#endif
    toDirname(buf);
}

#ifdef _WIN32
/* 查询当前进程令牌是否已提升（管理员），用于决定是否需要弹出 UAC。 */
static int isElevated(void) {
    HANDLE token = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return 0;
    TOKEN_ELEVATION elev = {0};
    DWORD n = 0;
    int ok = GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &n)
             && elev.TokenIsElevated;
    CloseHandle(token);
    return ok;
}

/* 实际打开目录请求创建子目录权限，比只看只读属性更接近后续复制和重命名的权限需求。 */
static int canWriteDir(const wchar_t *dir) {
    wchar_t path[PATH_BUF];
    /* "E:" 打开的是 E 盘当前目录而非根目录，必须追加反斜杠。 */
    wsnprintf(path, PATH_BUF, L"%ls\\", dir);
    HANDLE h = CreateFileW(path, FILE_ADD_SUBDIRECTORY,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    CloseHandle(h);
    return 1;
}

/* 以管理员身份重新启动自身，并原样带上原参数；成功提交 UAC 后由新进程继续更新。 */
static int restartElevated(int wargc, wchar_t **wargv) {
    wchar_t exePath[PATH_BUF];
    if (!GetModuleFileNameW(NULL, exePath, PATH_BUF))
        return -1;
    exePath[PATH_BUF - 1] = L'\0';

    // 每个参数单独加引号，保留安装目录等路径中的空格。
    wchar_t params[PATH_BUF * 4];
    size_t cap = PATH_BUF * 4;
    int pos = 0;
    params[0] = L'\0';
    for (int i = 1; i < wargc; i++) {
        int n = _snwprintf(params + pos, cap - pos,
                           pos ? L" \"%ls\"" : L"\"%ls\"", wargv[i]);
        if (n < 0 || (size_t)pos + (size_t)n >= cap)
            return -1;
        pos += n;
    }

    wchar_t cwd[PATH_BUF];
    findExeDir(cwd, PATH_BUF);

    // runas 触发 UAC；提权进程从自身所在目录启动，不继承旧的工作目录。
    SHELLEXECUTEINFOW sei = {0};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exePath;
    sei.lpParameters = params;
    sei.lpDirectory = cwd[0] ? cwd : NULL;
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei))
        return -1;
    if (sei.hProcess)
        CloseHandle(sei.hProcess);
    return 0;
}

/* 等待主程序退出。进程已不存在时 OpenProcess 失败，按已退出处理，避免失效 PID 卡住更新。 */
static int waitForProcessExit(unsigned long pid, int timeoutMs) {
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return 0;
    DWORD r = WaitForSingleObject(h, (DWORD)timeoutMs);
    CloseHandle(h);
    return (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED) ? 0 : -1;
}
#else
/* Unix 没有可等待的进程句柄，用信号 0 探测进程是否存在，并定时重试。 */
static int waitForProcessExit(unsigned long pid, int timeoutMs) {
    if (pid == 0) return 0;
    for (int elapsed = 0; elapsed < timeoutMs; elapsed += 100) {
        if (kill((pid_t)pid, 0) != 0 && errno == ESRCH) return 0;
        usleep(100 * 1000);
    }
    return -1;
}
#endif

/*
 * 调用发行包自带的 hpatchz，基于旧目录和补丁生成完整的 newDir。
 * 不直接修改旧目录，补丁失败时仍可启动原版本。
 */
static int runHpatchz(const pchar *dir, const pchar *oldDir,
                      const pchar *patchFile, const pchar *newDir) {
#ifdef _WIN32
    wchar_t hpatchz[PATH_BUF];
    wsnprintf(hpatchz, PATH_BUF, L"%ls\\hpatchz.exe", dir);

    logMsg("running: " PFMT " -f \"" PFMT "\" \"" PFMT "\" \"" PFMT "\"",
           hpatchz, oldDir, patchFile, newDir);

    wchar_t cmd[PATH_BUF * 2];
    wsnprintf(cmd, PATH_BUF * 2, L"\"%ls\" -f \"%ls\" \"%ls\" \"%ls\"",
               hpatchz, oldDir, patchFile, newDir);

    // 用可继承的句柄接住子进程输出，并追加到更新器日志，否则看不到补丁失败原因。
    SECURITY_ATTRIBUTES sa = { .nLength = sizeof(sa), .bInheritHandle = TRUE };
    HANDLE hLog = g_log
        ? CreateFileW(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                      &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
        : INVALID_HANDLE_VALUE;

    STARTUPINFOW si = { .cb = sizeof(si) };
    if (hLog != INVALID_HANDLE_VALUE) {
        si.dwFlags    = STARTF_USESTDHANDLES;
        si.hStdOutput = hLog;
        si.hStdError  = hLog;
    }

    PROCESS_INFORMATION pi = {0};
    if (!CreateProcessW(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
        return -1;
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
    return code == 0 ? 0 : (int)code;

#else
    char hpatchz[PATH_BUF];
    snprintf(hpatchz, sizeof(hpatchz), "%s/hpatchz", dir);

    logMsg("running: " PFMT " -f \"" PFMT "\" \"" PFMT "\" \"" PFMT "\"",
           hpatchz, oldDir, patchFile, newDir);

    // 让子进程的 stdout 和 stderr 都写入同一日志文件。
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    if (g_log) {
        int fd = fileno(g_log);
        posix_spawn_file_actions_adddup2(&actions, fd, STDOUT_FILENO);
        posix_spawn_file_actions_adddup2(&actions, fd, STDERR_FILENO);
    }

    pid_t child;
    char *argv[] = {hpatchz, "-f", (char *)oldDir, (char *)patchFile,
                    (char *)newDir, NULL};
    int err = posix_spawn(&child, hpatchz, &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (err != 0) return -1;

    int status = 0;
    if (waitpid(child, &status, 0) == -1) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

static int hasDir(const pchar *dir) {
#ifdef _WIN32
    DWORD attr = GetFileAttributesW(dir);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(dir, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static int hasFile(const pchar *path) {
#ifdef _WIN32
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

#ifdef _WIN32
/* 静默递归删除目录，不弹确认框或错误界面，适合后台更新器使用。 */
static void deleteDir(const wchar_t *dir) {
    // Shell 文件操作要求 pFrom 以双 NUL 结尾，因此多留两个宽字符并全部清零。
    wchar_t buf[PATH_BUF + 2];
    memset(buf, 0, sizeof(buf));
    wcsncpy(buf, dir, PATH_BUF);

    SHFILEOPSTRUCTW op = {0};
    op.wFunc  = FO_DELETE;
    op.pFrom  = buf;
    op.fFlags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
    SHFileOperationW(&op);
}
#else
static int deletePath(const char *path, const struct stat *sb, int t, struct FTW *f) {
    (void)sb; (void)t; (void)f;
    return remove(path);
}

/* FTW_DEPTH 保证先删子项再删目录；FTW_PHYS 不跟随符号链接，避免删到链接指向的外部文件。 */
static void deleteDir(const char *dir) {
    nftw(dir, deletePath, 64, FTW_DEPTH | FTW_PHYS);
}
#endif

#ifdef _WIN32
/* 跨卷搬移时递归复制目录；返回非零表示复制未完成或被取消，由调用方清理半成品。 */
static int copyDir(const wchar_t *from, const wchar_t *to) {
    // 源和目标的路径缓冲区都必须以双 NUL 结尾。
    wchar_t fromBuf[PATH_BUF + 2], toBuf[PATH_BUF + 2];
    memset(fromBuf, 0, sizeof(fromBuf));
    memset(toBuf, 0, sizeof(toBuf));
    wcsncpy(fromBuf, from, PATH_BUF);
    wcsncpy(toBuf, to, PATH_BUF);

    SHFILEOPSTRUCTW op = {0};
    op.wFunc  = FO_COPY;
    op.pFrom  = fromBuf;
    op.pTo    = toBuf;
    op.fFlags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT | FOF_NOCONFIRMMKDIR;
    return (SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted) ? 0 : -1;
}

/* 只匹配 Inno Setup 的卸载器文件（unins*.exe/.dat/.msg），不搬运其他临时文件。 */
static int matchUninstaller(const wchar_t *name) {
    if (_wcsnicmp(name, L"unins", 5) != 0) return 0;
    const wchar_t *dot = wcsrchr(name, L'.');
    if (!dot) return 0;
    return _wcsicmp(dot, L".exe") == 0
        || _wcsicmp(dot, L".dat") == 0
        || _wcsicmp(dot, L".msg") == 0;
}

/*
 * 新版发行包不含安装器生成的卸载程序，替换前从旧目录复制到新目录，
 * 保留控制面板中的卸载入口和卸载所需的记录文件。
 */
static void installUninstaller(const wchar_t *appDir, const wchar_t *newDir) {
    wchar_t pattern[PATH_BUF];
    wsnprintf(pattern, PATH_BUF, L"%ls\\unins*", appDir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!matchUninstaller(fd.cFileName)) continue;
        wchar_t from[PATH_BUF], to[PATH_BUF];
        wsnprintf(from, PATH_BUF, L"%ls\\%ls", appDir, fd.cFileName);
        wsnprintf(to, PATH_BUF, L"%ls\\%ls", newDir, fd.cFileName);
        CopyFileW(from, to, FALSE);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

/*
 * 自更新不经过安装器，需要手动同步 Windows 卸载项的显示版本。
 * 先规范化并比对 InstallLocation，只有确实是当前安装目录才写注册表，
 * 避免提权后误改其他用户的安装记录或为便携版创建残留信息。
 */
static void setUninstallVersion(const wchar_t *appDir, const wchar_t *version) {
    static const wchar_t subkey[] =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{C7E5C3F5-8579-4C76-BC5F-2D18D82FD9B8}_is1";
    static const wchar_t displayName[] = L"Ghost Downloader";
    HKEY roots[] = { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE };

    wchar_t longApp[PATH_BUF];
    DWORD appNormLen = GetLongPathNameW(appDir, longApp, PATH_BUF);
    if (appNormLen > 0 && appNormLen < PATH_BUF)
        appDir = longApp;
    size_t appLen = wcslen(appDir);
    while (appLen > 0 && (appDir[appLen - 1] == L'\\' || appDir[appLen - 1] == L'/'))
        appLen--;
    if (appLen == 0)
        return;

    // 当前用户和本机安装都可能存在记录，逐个核对安装位置后更新。
    for (int i = 0; i < 2; i++) {
        HKEY readKey = NULL;
        if (RegOpenKeyExW(roots[i], subkey, 0, KEY_QUERY_VALUE, &readKey) != ERROR_SUCCESS)
            continue;

        wchar_t regPath[PATH_BUF];
        DWORD type = 0, size = sizeof(regPath) - sizeof(wchar_t);
        int matched = 0;
        if (RegQueryValueExW(readKey, L"InstallLocation", NULL, &type, (BYTE *)regPath, &size) == ERROR_SUCCESS
            && type == REG_SZ) {
            regPath[size / sizeof(wchar_t)] = L'\0';
            wchar_t longReg[PATH_BUF];
            DWORD regNormLen = GetLongPathNameW(regPath, longReg, PATH_BUF);
            const wchar_t *installed = (regNormLen > 0 && regNormLen < PATH_BUF) ? longReg : regPath;
            size_t len = wcslen(installed);
            while (len > 0 && (installed[len - 1] == L'\\' || installed[len - 1] == L'/'))
                len--;
            matched = (len == appLen && _wcsnicmp(installed, appDir, appLen) == 0);
        }
        RegCloseKey(readKey);
        if (!matched)
            continue;

        HKEY writeKey = NULL;
        LSTATUS err = RegOpenKeyExW(roots[i], subkey, 0, KEY_SET_VALUE, &writeKey);
        if (err != ERROR_SUCCESS) {
            logMsg("open uninstall key for write failed (root=%d, err=%ld)", i, err);
            continue;
        }
        LSTATUS verErr = RegSetValueExW(
            writeKey, L"DisplayVersion", 0, REG_SZ,
            (const BYTE *)version, (DWORD)((wcslen(version) + 1) * sizeof(wchar_t)));
        LSTATUS nameErr = RegSetValueExW(
            writeKey, L"DisplayName", 0, REG_SZ,
            (const BYTE *)displayName, sizeof(displayName));
        if (verErr == ERROR_SUCCESS && nameErr == ERROR_SUCCESS)
            logMsg("updated uninstall DisplayVersion -> " PFMT, version);
        else
            logMsg("write uninstall metadata failed (ver=%ld, name=%ld)", verErr, nameErr);
        RegCloseKey(writeKey);
    }
}
#else
/* 逐块复制普通文件并沿用源权限；失败时删除未写完的目标，避免留下损坏文件。 */
static int copyFile(const char *from, const char *to, mode_t mode) {
    FILE *in = fopen(from, "rb");
    if (!in) return -1;
    FILE *out = fopen(to, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }
    char buf[65536];
    size_t n;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            ok = 0;
            break;
        }
    }
    if (ferror(in)) ok = 0;
    if (ok && fchmod(fileno(out), mode & 0777) != 0) ok = 0;
    fclose(in);
    if (fclose(out) != 0) ok = 0;
    if (!ok) {
        remove(to);
        return -1;
    }
    return 0;
}

/* 递归复制目录，保留目录和文件权限，并原样重建符号链接。 */
static int copyDir(const char *from, const char *to) {
    struct stat st;
    if (stat(from, &st) != 0) return -1;
    if (mkdir(to, st.st_mode & 0777) != 0 && errno != EEXIST)
        return -1;

    DIR *d = opendir(from);
    if (!d) return -1;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char fromChild[PATH_BUF], toChild[PATH_BUF];
        int n1 = snprintf(fromChild, sizeof(fromChild), "%s/%s", from, ent->d_name);
        int n2 = snprintf(toChild, sizeof(toChild), "%s/%s", to, ent->d_name);
        if (n1 < 0 || n1 >= (int)sizeof(fromChild)
            || n2 < 0 || n2 >= (int)sizeof(toChild)) {
            closedir(d);
            return -1;
        }
        if (lstat(fromChild, &st) != 0) {
            closedir(d);
            return -1;
        }
        if (S_ISLNK(st.st_mode)) {
            // 只复制链接本身及目标文本，不跟随链接去复制外部内容。
            char target[PATH_BUF];
            ssize_t linkLen = readlink(fromChild, target, sizeof(target) - 1);
            if (linkLen < 0 || (size_t)linkLen >= sizeof(target) - 1) {
                closedir(d);
                return -1;
            }
            target[linkLen] = '\0';
            if (symlink(target, toChild) != 0) {
                closedir(d);
                return -1;
            }
        } else if (S_ISDIR(st.st_mode)) {
            if (copyDir(fromChild, toChild) != 0) {
                closedir(d);
                return -1;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (copyFile(fromChild, toChild, st.st_mode) != 0) {
                closedir(d);
                return -1;
            }
        }
    }
    closedir(d);
    return 0;
}
#endif

/* 移动目录；失败时保证 from 保持原样且 to 不存在，调用方可以安全回退。 */
static int moveDir(const pchar *from, const pchar *to) {
#ifdef _WIN32
    // 短暂的文件占用可能随旧进程收尾而释放，按指数退避重试，累计约 25 秒。
    for (int i = 0; i < 8; i++) {
        /*
         * 跨卷目录直接移动可能只返回 ERROR_ACCESS_DENIED，掩盖真实原因；
         * 调用时标志传 0，才能得到 ERROR_NOT_SAME_DEVICE，再由下面自行复制。
         */
        if (MoveFileExW(from, to, 0)) return 0;
        DWORD err = GetLastError();
        if (err == ERROR_NOT_SAME_DEVICE) {
            // 不同卷不能原子重命名，只能完整复制后删除源目录；复制失败要清掉半成品目标。
            logMsg("cross-volume, copying \"" PFMT "\" -> \"" PFMT "\"", from, to);
            if (copyDir(from, to) != 0) {
                logMsg("copy failed");
                deleteDir(to);
                return -1;
            }
            deleteDir(from);
            return 0;
        }
        logMsg("rename \"" PFMT "\" -> \"" PFMT "\" failed (err=%lu), retry %d",
               from, to, err, i + 1);
        Sleep(200u << (i < 5 ? i : 5));
    }
    return -1;
#else
    if (rename(from, to) == 0) return 0;
    if (errno == EXDEV) {
        // 跨文件系统同样降级为复制加删除，失败不留下不完整的 to。
        logMsg("cross-device, copying \"" PFMT "\" -> \"" PFMT "\"", from, to);
        if (copyDir(from, to) != 0) {
            logMsg("copy failed");
            deleteDir(to);
            return -1;
        }
        deleteDir(from);
        return 0;
    }
    logMsg("rename \"" PFMT "\" -> \"" PFMT "\" failed: %s", from, to, strerror(errno));
    return -1;
#endif
}

/*
 * 计算便携版数据目录在更新后的新树中的位置。
 * 可执行文件位于 appDir 的子目录时保留相同的相对层级，并拒绝目录外的路径，避免把数据复制到新树之外。
 */
static int buildNewPortableFolder(pchar *dst, size_t len,
                                 const pchar *appDir, const pchar *newDir,
                                 const pchar *exeDir) {
#ifdef _WIN32
    size_t appLen = wcslen(appDir);
    while (appLen > 0 && (appDir[appLen - 1] == L'\\' || appDir[appLen - 1] == L'/'))
        appLen--;
    if (appLen == 0) return -1;
    if (_wcsnicmp(exeDir, appDir, appLen) != 0) return -1;
    if (exeDir[appLen] != L'\\' && exeDir[appLen] != L'/' && exeDir[appLen] != L'\0')
        return -1;
    const wchar_t *rest = exeDir + appLen;
    while (*rest == L'\\' || *rest == L'/') rest++;
    if (*rest)
        wsnprintf(dst, len, L"%ls\\%ls\\GhostDownloader", newDir, rest);
    else
        wsnprintf(dst, len, L"%ls\\GhostDownloader", newDir);
#else
    size_t appLen = strlen(appDir);
    while (appLen > 0 && appDir[appLen - 1] == '/')
        appLen--;
    if (appLen == 0) return -1;
    if (strncmp(exeDir, appDir, appLen) != 0) return -1;
    if (exeDir[appLen] != '/' && exeDir[appLen] != '\0')
        return -1;
    const char *rest = exeDir + appLen;
    while (*rest == '/') rest++;
    if (*rest)
        snprintf(dst, len, "%s/%s/GhostDownloader", newDir, rest);
    else
        snprintf(dst, len, "%s/GhostDownloader", newDir);
#endif
    return 0;
}

#ifdef __APPLE__
/*
 * 应用包内有些 Resources 需要在 Contents/MacOS 下保留同名符号链接。
 * 全量更新后这些链接可能缺失，这里只给缺失项补建，避免破坏应用包结构与签名。
 */
static void restructureBundle(const char *appDir) {
    char macosDir[PATH_BUF], resourcesDir[PATH_BUF];
    snprintf(macosDir, sizeof(macosDir), "%s/Contents/MacOS", appDir);
    snprintf(resourcesDir, sizeof(resourcesDir), "%s/Contents/Resources", appDir);

    DIR *d = opendir(resourcesDir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char macosPath[PATH_BUF], target[PATH_BUF];
        snprintf(macosPath, sizeof(macosPath), "%s/%s", macosDir, ent->d_name);

        struct stat st;
        if (lstat(macosPath, &st) == 0) continue;

        snprintf(target, sizeof(target), "../Resources/%s", ent->d_name);
        if (symlink(target, macosPath) == 0)
            logMsg("symlink %s -> %s", ent->d_name, target);
    }
    closedir(d);
}
#endif

#if defined(__APPLE__) || defined(__linux__)
/* 使用系统提供的原子目录交换，交换失败时两个目录都留在原位。 */
static int swapDirs(const char *a, const char *b) {
#ifdef __APPLE__
    return renamex_np(a, b, RENAME_SWAP);
#else
    return renameat2(AT_FDCWD, a, AT_FDCWD, b, RENAME_EXCHANGE);
#endif
}
#endif

/*
 * 用 newDir 替换 appDir：先保留便携数据和卸载器，再移走旧目录、放入新目录。
 * 任何一步失败都尽量保持或恢复旧目录，返回 0 表示新目录已就位。
 */
static int install(const pchar *appDir, const pchar *newDir,
                   const pchar *backupDir, const pchar *exeDir) {
    if (!hasDir(newDir))
        return -1;

#ifdef _WIN32
    /* argv 与 sys.executable 可能混用 8.3 短路径和长路径，统一后才能正确比较前缀、定位便携数据。 */
    wchar_t longApp[PATH_BUF], longExe[PATH_BUF], longNew[PATH_BUF];
    if (GetLongPathNameW(appDir, longApp, PATH_BUF))
        appDir = longApp;
    if (GetLongPathNameW(exeDir, longExe, PATH_BUF))
        exeDir = longExe;
    if (GetLongPathNameW(newDir, longNew, PATH_BUF))
        newDir = longNew;
#endif

    pchar portableSrc[PATH_BUF], portableDst[PATH_BUF];
#ifdef _WIN32
    wsnprintf(portableSrc, PATH_BUF, L"%ls\\GhostDownloader", exeDir);
#else
    snprintf(portableSrc, sizeof(portableSrc), "%s/GhostDownloader", exeDir);
#endif
    // 便携数据不属于发行包，要从旧安装位置复制到新树；复制失败就中止，不能用空数据启动新版。
    if (hasDir(portableSrc)) {
        if (buildNewPortableFolder(portableDst, PATH_BUF, appDir, newDir, exeDir) != 0)
            return -1;
        // 清掉上次失败可能留下的目录，并确认确实删净，避免新旧数据混在一起。
        deleteDir(portableDst);
        if (hasDir(portableDst))
            return -1;
        if (copyDir(portableSrc, portableDst) != 0)
            return -1;
    }
#ifdef _WIN32
    // 保留安装器生成的卸载程序，否则新目录上线后控制面板无法卸载。
    installUninstaller(appDir, newDir);
#endif

    int swapOk = 0;
#if defined(__APPLE__) || defined(__linux__)
    if (swapDirs(newDir, appDir) == 0) {
        /*
         * 交换后 newDir 里是旧版本目录。必须挪到 backupDir 或删除，
         * 否则下次更新看到 newDir 已存在，可能把陈旧目录当作新版本复用。
         */
        if (rename(newDir, backupDir) != 0) {
            logMsg("rename old to backup failed (%s), deleting leftover", strerror(errno));
            deleteDir(newDir);
        }
        swapOk = 1;
    } else {
        logMsg("atomic swap failed (%s), falling back", strerror(errno));
    }
#endif
    if (!swapOk) {
        // Windows 等平台没有目录交换：先把旧目录挪到备份，再放入新目录。
        if (moveDir(appDir, backupDir) != 0)
            return -1;
        if (moveDir(newDir, appDir) != 0) {
            // 新目录未能就位时把旧目录搬回来，保证应用仍能启动。
            moveDir(backupDir, appDir);
            return -1;
        }
    }
    return 0;
}

#ifdef _WIN32
/*
 * 提权更新后不应把日常应用长期留在管理员权限下。
 * 从桌面 Shell 的任务栏进程复制当前登录用户的令牌，再用它启动新版。
 */
static int startAppAsUser(const wchar_t *exe) {
    HWND tray = FindWindowW(L"Shell_TrayWnd", NULL);
    if (!tray) return -1;
    DWORD pid = 0;
    GetWindowThreadProcessId(tray, &pid);
    if (!pid) return -1;

    HANDLE hProc = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!hProc) return -1;

    HANDLE hToken = NULL, hPrimary = NULL;
    int ok = -1;
    if (OpenProcessToken(hProc, TOKEN_DUPLICATE, &hToken) &&
        DuplicateTokenEx(hToken,
                         TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY |
                         TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
                         NULL, SecurityImpersonation, TokenPrimary, &hPrimary)) {
        wchar_t cmd[PATH_BUF];
        wsnprintf(cmd, PATH_BUF, L"\"%ls\"", exe);
        STARTUPINFOW si = { .cb = sizeof(si) };
        PROCESS_INFORMATION pi = {0};
        // 主令牌属于非提权的桌面用户，新应用因此以普通权限运行。
        if (CreateProcessAsUserW(hPrimary, NULL, cmd, NULL, NULL, FALSE,
                                 0, NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            ok = 0;
        }
    }
    if (hPrimary) CloseHandle(hPrimary);
    if (hToken) CloseHandle(hToken);
    CloseHandle(hProc);
    return ok;
}
#endif

/* 启动更新后的主程序；Windows 提权场景优先降回原用户，失败时才用当前身份直接创建进程。 */
static int startApp(const pchar *exe) {
#ifdef _WIN32
    if (isElevated() && startAppAsUser(exe) == 0)
        return 0;

    wchar_t cmd[PATH_BUF];
    wsnprintf(cmd, PATH_BUF, L"\"%ls\"", exe);

    STARTUPINFOW si = { .cb = sizeof(si) };
    PROCESS_INFORMATION pi = {0};
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
        return -1;

    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return 0;
#else
    pid_t child;
    char *argv[] = {(char *)exe, NULL};
    return posix_spawn(&child, exe, NULL, NULL, argv, environ) == 0 ? 0 : -1;
#endif
}

#ifdef __APPLE__
/*
 * macOS 安装到受保护目录时，通过系统授权服务申请管理员权限，
 * 再把更新器作为一次性 launchd 任务提交，由系统以 root 身份重新执行更新流程。
 */
static int restartElevated(const char *appDir, const char *appExe,
                           const char *patchFile) {
    char exePath[PATH_BUF];
    uint32_t size = sizeof(exePath);
    if (_NSGetExecutablePath(exePath, &size) != 0)
        return -1;

    AuthorizationRef auth = NULL;
    if (AuthorizationCreate(NULL, kAuthorizationEmptyEnvironment,
                            kAuthorizationFlagDefaults, &auth) != errAuthorizationSuccess)
        return -1;

    // 请求管理员权限，用户取消或授权失败时返回非零，由调用方重启旧版本。
    AuthorizationItem right = { "system.privilege.admin", 0, NULL, 0 };
    AuthorizationRights rights = { 1, &right };
    OSStatus st = AuthorizationCopyRights(
        auth, &rights, NULL,
        kAuthorizationFlagInteractionAllowed
            | kAuthorizationFlagPreAuthorize
            | kAuthorizationFlagExtendRights,
        NULL);
    if (st != errAuthorizationSuccess) {
        logMsg("authorization cancelled (%d)", (int)st);
        AuthorizationFree(auth, kAuthorizationFlagDefaults);
        return -1;
    }

    // 以 root 身份执行时没有原应用 PID 可等，因此第一项参数传 0。
    CFStringRef args[5];
    int nArgs = 0;
    args[nArgs++] = CFStringCreateWithCString(NULL, exePath, kCFStringEncodingUTF8);
    args[nArgs++] = CFSTR("0");
    args[nArgs++] = CFStringCreateWithCString(NULL, appDir, kCFStringEncodingUTF8);
    args[nArgs++] = CFStringCreateWithCString(NULL, appExe, kCFStringEncodingUTF8);
    if (patchFile)
        args[nArgs++] = CFStringCreateWithCString(NULL, patchFile, kCFStringEncodingUTF8);
    CFArrayRef progArgs = CFArrayCreate(NULL, (const void **)args, nArgs,
                                        &kCFTypeArrayCallBacks);

    // 描述一次性 launchd 任务：提交后立即运行，KeepAlive 为 false，任务结束或失败都不会被反复拉起。
    CFStringRef keys[] = {
        CFSTR("Label"),
        CFSTR("ProgramArguments"),
        CFSTR("RunAtLoad"),
        CFSTR("KeepAlive"),
    };
    CFTypeRef vals[] = {
        CFSTR("com.ghostdownloader.updater"),
        progArgs,
        kCFBooleanTrue,
        kCFBooleanFalse,
    };
    CFDictionaryRef job = CFDictionaryCreate(
        NULL, (const void **)keys, (const void **)vals, 4,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    CFErrorRef error = NULL;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    Boolean ok = SMJobSubmit(kSMDomainSystemLaunchd, job, auth, &error);
#pragma clang diagnostic pop
    if (!ok && error) {
        CFStringRef desc = CFErrorCopyDescription(error);
        char buf[256];
        CFStringGetCString(desc, buf, sizeof(buf), kCFStringEncodingUTF8);
        logMsg("SMJobSubmit failed: %s", buf);
        CFRelease(desc);
        CFRelease(error);
    }

    CFRelease(job);
    CFRelease(progArgs);
    for (int i = 0; i < nArgs; i++)
        if (args[i] != CFSTR("0")) CFRelease(args[i]);
    AuthorizationFree(auth, kAuthorizationFlagDefaults);

    return ok ? 0 : -1;
}
#endif

#ifdef _WIN32
/*
 * 更新器本身位于待替换的安装目录内，运行中的 exe 会阻止目录搬移。
 * 因此首次启动时先把自身和 hpatchz 复制到临时目录，再从那里重新启动接管更新。
 * 返回 1 表示已转交新进程，0 表示当前已在目录外无需迁移，-1 表示迁移失败。
 */
static int restartFromTemp(const wchar_t *appDir, int wargc, wchar_t **wargv) {
    wchar_t exePath[PATH_BUF], longExe[PATH_BUF], longApp[PATH_BUF];
    if (!GetModuleFileNameW(NULL, exePath, PATH_BUF))
        return 0;
    exePath[PATH_BUF - 1] = L'\0';
    if (!GetLongPathNameW(exePath, longExe, PATH_BUF))
        return 0;

    wchar_t appDirClean[PATH_BUF];
    wcsncpy(appDirClean, appDir, PATH_BUF - 1);
    appDirClean[PATH_BUF - 1] = L'\0';
    size_t cleanLen = wcslen(appDirClean);
    while (cleanLen > 0 && (appDirClean[cleanLen - 1] == L'\\' || appDirClean[cleanLen - 1] == L'/'))
        appDirClean[--cleanLen] = L'\0';
    if (!GetLongPathNameW(appDirClean, longApp, PATH_BUF))
        return 0;
    size_t len = wcslen(longApp);

    // 统一长路径后检查自身是否在 appDir 内，要求分隔符边界，避免误判前缀相同的相邻目录。
    if (_wcsnicmp(longExe, longApp, len) != 0)
        return 0;
    wchar_t c = longExe[len];
    if (c != L'\\' && c != L'/')
        return 0;

    // 固定放在临时目录的 gd_updater 子目录，并带上后续可能用到的补丁工具。
    wchar_t tempDir[PATH_BUF];
    if (!GetTempPathW(PATH_BUF, tempDir))
        return -1;
    size_t tempLen = wcslen(tempDir);
    if (tempLen < PATH_BUF - 11)
        wcsncat(tempDir, L"gd_updater", PATH_BUF - tempLen - 1);
    CreateDirectoryW(tempDir, NULL);

    wchar_t srcHpatchz[PATH_BUF], dstUpdater[PATH_BUF], dstHpatchz[PATH_BUF];
    wsnprintf(dstUpdater, PATH_BUF, L"%ls\\updater.exe", tempDir);
    wsnprintf(srcHpatchz, PATH_BUF, L"%ls\\hpatchz.exe", appDirClean);
    wsnprintf(dstHpatchz, PATH_BUF, L"%ls\\hpatchz.exe", tempDir);

    // 不覆盖已存在的临时文件，避免改写可能仍在运行的旧更新器副本。
    if (!CopyFileW(exePath, dstUpdater, FALSE) ||
        !CopyFileW(srcHpatchz, dstHpatchz, FALSE))
        return -1;

    // 重新拼接命令行，让临时副本原样继承应用 PID、安装路径、补丁路径和版本。
    wchar_t cmd[PATH_BUF * 4];
    size_t cmdSize = PATH_BUF * 4;
    int pos = _snwprintf(cmd, cmdSize, L"\"%ls\"", dstUpdater);
    if (pos < 0 || (size_t)pos >= cmdSize) return -1;
    int truncated = 0;
    for (int i = 1; i < wargc && (size_t)pos < cmdSize; i++) {
        int n = _snwprintf(cmd + pos, cmdSize - pos, L" \"%ls\"", wargv[i]);
        if (n < 0 || (size_t)pos + (size_t)n >= cmdSize) { truncated = 1; break; }
        pos += n;
    }
    cmd[cmdSize - 1] = L'\0';
    if (truncated) return -1;

    // 临时副本独立运行，工作目录也设为临时目录，原更新器退出后不会留下占用安装目录的句柄。
    STARTUPINFOW si = { .cb = sizeof(si) };
    PROCESS_INFORMATION pi = {0};
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE,
                        DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP,
                        NULL, tempDir, &si, &pi))
        return -1;

    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return 1;
}

/* 判断进程是否从应用目录内启动，要求完整目录边界。 */
static int isInAppDir(const wchar_t *path, const wchar_t *appDir) {
    size_t len = wcslen(appDir);
    while (len > 0 && (appDir[len - 1] == L'\\' || appDir[len - 1] == L'/'))
        len--;
    if (len == 0 || _wcsnicmp(path, appDir, len) != 0)
        return 0;
    wchar_t next = path[len];
    return next == L'\\' || next == L'/' || next == L'\0';
}

/*
 * 替换安装目录前结束其中仍在运行的进程。
 * 更新期间重新打开的旧版本会加载目录内的 DLL，导致目录移动失败并退回旧版本。
 */
static void stopProcessesInAppDir(const wchar_t *appDir) {
    // 进程映像可能返回短路径，统一成长路径再比较。
    wchar_t longApp[PATH_BUF];
    if (GetLongPathNameW(appDir, longApp, PATH_BUF))
        appDir = longApp;

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return;
    PROCESSENTRY32W entry = { .dwSize = sizeof(entry) };
    if (Process32FirstW(snapshot, &entry)) {
        do {
            // 更新器自己可能仍位于应用目录，不能结束自身。
            if (entry.th32ProcessID == GetCurrentProcessId())
                continue;
            HANDLE process = OpenProcess(
                PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE,
                FALSE, entry.th32ProcessID);
            if (!process)
                continue;
            wchar_t exePath[PATH_BUF];
            DWORD pathLen = PATH_BUF;
            if (QueryFullProcessImageNameW(process, 0, exePath, &pathLen)) {
                wchar_t longExe[PATH_BUF];
                if (GetLongPathNameW(exePath, longExe, PATH_BUF)) {
                    wcsncpy(exePath, longExe, PATH_BUF - 1);
                    exePath[PATH_BUF - 1] = L'\0';
                }
                if (isInAppDir(exePath, appDir)) {
                    logMsg("stopping process %lu before replacing app dir: " PFMT,
                           entry.th32ProcessID, exePath);
                    if (TerminateProcess(process, 1) != 0)
                        // 等进程退出并释放文件映射后再替换目录。
                        WaitForSingleObject(process, 5000);
                    else
                        logMsg("terminate failed (err=%lu)", GetLastError());
                }
            }
            CloseHandle(process);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
}
#endif

/*
 * 更新主流程：
 * 1. 等待主程序退出；Windows 先迁到临时目录，必要时申请提权。
 * 2. 把完整包或补丁准备到 appDir_new。
 * 3. 替换安装目录，启动新版并同步卸载信息；失败则回滚或至少重启旧版。
 */
int main(int argc, char *argv[]) {
    if (argc < 4 || argc > 6) {
        fprintf(stderr, "usage: updater <appPID> <appDir> <appExe> [patchFile [version]]\n");
        return EXIT_BAD_ARGS;
    }

#ifdef _WIN32
    int wargc;
    wchar_t **wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv || wargc < 4) return EXIT_BAD_ARGS;

    // 若自身位于安装目录，这里只负责启动临时副本；新副本会重新走完 main。
    int relocated = restartFromTemp(wargv[2], wargc, wargv);
    if (relocated > 0)
        return EXIT_OK;

    // wargv[1] 为应用 PID，[2] 为安装目录，[3] 为主程序路径；后两项分别是补丁/暂存目录和版本号。
    unsigned long appPid = wcstoul(wargv[1], NULL, 10);
    const wchar_t *appDir    = wargv[2];
    const wchar_t *appExe    = wargv[3];
    const wchar_t *patchFile = wargc >= 5 ? wargv[4] : NULL;
    const wchar_t *version   = wargc >= 6 ? wargv[5] : NULL;

    wchar_t longAppExe[PATH_BUF];
    if (GetLongPathNameW(appExe, longAppExe, PATH_BUF))
        appExe = longAppExe;
#else
    unsigned long appPid = strtoul(argv[1], NULL, 10);
    const char   *appDir    = argv[2];
    const char   *appExe    = argv[3];
    const char   *patchFile = argc >= 5 ? argv[4] : NULL;
#endif

    // 新目录和备份目录与安装目录同级，放在同一磁盘卷上才能用重命名完成替换。
    pchar newDir[PATH_BUF], backupDir[PATH_BUF], updaterDir[PATH_BUF], exeDir[PATH_BUF];
#ifdef _WIN32
    wsnprintf(newDir,    PATH_BUF, L"%ls_new",    appDir);
    wsnprintf(backupDir, PATH_BUF, L"%ls_backup", appDir);
    wcsncpy(exeDir, appExe, PATH_BUF - 1);
    exeDir[PATH_BUF - 1] = L'\0';
#else
    snprintf(newDir,    sizeof(newDir),    "%s_new",    appDir);
    snprintf(backupDir, sizeof(backupDir), "%s_backup", appDir);
    snprintf(exeDir, sizeof(exeDir), "%s", appExe);
#endif
    toDirname(exeDir);
    findExeDir(updaterDir, PATH_BUF);

    openLog(exeDir);
#ifdef _WIN32
    if (relocated < 0) {
        logMsg("cannot copy updater out of appDir");
        closeLog();
        return EXIT_RENAME_FAILED;
    }
    /* 进程的工作目录也会阻止目录重命名，切换到更新器自身所在目录（临时目录）后再更新。 */
    if (updaterDir[0] && !SetCurrentDirectoryW(updaterDir))
        logMsg("SetCurrentDirectory \"" PFMT "\" failed (err=%lu)",
               updaterDir, GetLastError());
#endif
    logMsg("   __________     __  ______  ____  ___  ________________");
    logMsg("  / ____/ __ \\   / / / / __ \\/ __ \\/   |/_  __/ ____/ __ \\");
    logMsg(" / / __/ / / /  / / / / /_/ / / / / /| | / / / __/ / /_/ /");
    logMsg("/ /_/ / /_/ /  / /_/ / ____/ /_/ / ___ |/ / / /___/ _, _/");
    logMsg("\\____/_____/   \\____/_/   /_____/_/  |_/_/ /_____/_/ |_|");
#ifdef _WIN32
    const wchar_t *patchLabel = patchFile ? patchFile : L"(full)";
#else
    const char *patchLabel = patchFile ? patchFile : "(full)";
#endif
    logMsg("pid=%lu appDir=\"" PFMT "\" exe=\"" PFMT "\" patch=\"" PFMT "\"",
           appPid, appDir, appExe, patchLabel);

    // 主程序仍在运行时会占用可执行文件和任务数据，必须等它完全退出才开始改动安装目录。
    logMsg("waiting for app %lu ...", appPid);
    if (waitForProcessExit(appPid, 30000) != 0) {
        logMsg("timeout");
        closeLog();
        return EXIT_WAIT_TIMEOUT;
    }
    logMsg("app exited");

#ifdef _WIN32
    /* New Dir and Backup Dir are created next to App Dir. */
    wchar_t parentDir[PATH_BUF];
    wcsncpy(parentDir, appDir, PATH_BUF - 1);
    parentDir[PATH_BUF - 1] = L'\0';
    toDirname(parentDir);
    // 安装目录和父目录都要可写：前者要被移走，后者存放同级的新目录和备份。
    if (!canWriteDir(appDir) || !canWriteDir(parentDir)) {
        if (!isElevated()) {
            // 普通权限不足时请求管理员权限重启自己；当前进程只负责提交，不继续修改文件。
            logMsg("appDir or its parent not writable, elevating");
            closeLog();
            int elevated = restartElevated(wargc, wargv);
            if (elevated != 0)
                startApp(appExe);
            LocalFree(wargv);
            return elevated == 0 ? EXIT_OK : EXIT_RENAME_FAILED;
        }
        logMsg("appDir or its parent not writable after elevation");
        closeLog();
        startApp(appExe);
        return EXIT_RENAME_FAILED;
    }
#endif

    // 备份只有新版成功启动后才有意义，先清掉上次更新可能遗留的旧备份。
    deleteDir(backupDir);

    // patchFile 是目录时表示完整包已由主程序解压到暂存目录；否则是等待应用的增量补丁文件。
    int isStagedDir = patchFile && hasDir(patchFile);

    if (patchFile) {
        if (isStagedDir) {
            /* 已有的 newDir 可能是上次失败留下的旧树或不完整内容，暂存目录才是本次最新版本，先清空目标。 */
            deleteDir(newDir);
            logMsg("moving staged dir " PFMT " -> " PFMT, patchFile, newDir);
            if (hasDir(newDir) || moveDir(patchFile, newDir) != 0) {
                logMsg("move staged dir failed");
                closeLog();
                startApp(appExe);
                return EXIT_RENAME_FAILED;
            }
        } else if (hasDir(newDir)) {
            // newDir 可能在上次更新时已生成完毕，无需重复应用同一个补丁。
            logMsg("reusing " PFMT, newDir);
        } else if (runHpatchz(updaterDir, appDir, patchFile, newDir) != 0) {
            // 补丁失败时清掉不完整的新目录和失效补丁，防止下次误复用，然后重启旧版。
            logMsg("hpatchz failed");
            deleteDir(newDir);
            closeLog();
#ifdef _WIN32
            _wremove(patchFile);
#else
            remove(patchFile);
#endif
            startApp(appExe);
            return EXIT_PATCH_FAILED;
        } else {
            logMsg("patch applied");
        }
    }

#ifdef _WIN32
    // 残留进程会锁住安装目录，必须在搬移目录前清理。
    stopProcessesInAppDir(appDir);
    // 更新日志位于应用目录时也会阻止目录移动，先关闭日志句柄。
    closeLog();
#endif
    // 补丁已经展开到 newDir，替换前删除补丁文件；若仍能读到说明删除失败，此时中止并重启旧版。
    if (patchFile && !isStagedDir) {
#ifdef _WIN32
        _wremove(patchFile);
#else
        remove(patchFile);
#endif
        if (hasFile(patchFile)) {
            openLog(exeDir);
            logMsg("cannot delete patch");
            closeLog();
            startApp(appExe);
            return EXIT_RENAME_FAILED;
        }
    }
    if (install(appDir, newDir, backupDir, exeDir) != 0) {
#ifdef __APPLE__
        if (geteuid() != 0) {
            // macOS 普通用户无法替换受保护目录，带原参数请求管理员权限重新执行更新。
            openLog(exeDir);
            logMsg("install failed, requesting elevation");
            if (restartElevated(appDir, appExe, patchFile) == 0) {
                logMsg("elevation submitted");
                closeLog();
                return EXIT_OK;
            }
            logMsg("elevation failed or cancelled");
            closeLog();
            startApp(appExe);
            return EXIT_RENAME_FAILED;
        }
#endif
        openLog(exeDir);
        logMsg("install failed");
        closeLog();
        startApp(appExe);
        return EXIT_RENAME_FAILED;
    }
    openLog(exeDir);
    logMsg("installed");

#ifdef __APPLE__
    // 全量替换后修复 macOS 应用包的资源链接。
    restructureBundle(appDir);
#endif

#ifndef _WIN32
    /* 旧进程可能从安装目录启动，其 cwd 随目录替换可能指向将被删除的备份目录；切到新安装目录再收尾。 */
    if (chdir(appDir) != 0)
        logMsg("chdir \"" PFMT "\" failed: %s", appDir, strerror(errno));
#endif

    logMsg("starting " PFMT, appExe);
    if (startApp(appExe) != 0) {
        // 新版无法启动时恢复旧目录：先把新版挪到 newDir，再把备份放回 appDir，最后清理新版。
        logMsg("start failed, rolling back");
        closeLog();
        if (hasDir(backupDir) && moveDir(appDir, newDir) == 0) {
            if (moveDir(backupDir, appDir) == 0)
                deleteDir(newDir);
            else
                moveDir(newDir, appDir);
        }
        return EXIT_LAUNCH_FAILED;
    }

#ifdef _WIN32
    // 新版本已成功启动才更新卸载项版本号；启动失败回滚时注册表仍保留旧版本信息。
    if (version && version[0])
        setUninstallVersion(appDir, version);
#endif

    // 收尾删除旧版本备份，保留新安装目录和更新日志。
    deleteDir(backupDir);
    logMsg("ok");
    closeLog();
#ifdef _WIN32
    LocalFree(wargv);
#endif
    return EXIT_OK;
}
