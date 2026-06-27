#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include <errno.h>

#ifdef _WIN32
    #include <windows.h>
    #include <shellapi.h>
    #include <direct.h>
    #define PATH_SEP '\\'
    #define OS_NAME "Windows"
    #define mkdir_do(path) _mkdir(path)
    #define rmdir_do _rmdir
    typedef CRITICAL_SECTION mutex_t;
    #define mutex_init(m)   InitializeCriticalSection(m)
    #define mutex_lock(m)   EnterCriticalSection(m)
    #define mutex_unlock(m) LeaveCriticalSection(m)
    #define mutex_destroy(m) DeleteCriticalSection(m)
    typedef HANDLE thread_t;
    #define thread_create(t, f, p)  ((*(t) = CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)(f), (p), 0, NULL)) != NULL)
    #define thread_join(t)          WaitForSingleObject(t, INFINITE); CloseHandle(t)
    #define sleep_ms(ms)            Sleep(ms)
#else
    #include <unistd.h>
    #include <sys/utsname.h>
    #include <sys/wait.h>
    #include <pthread.h>
    #include <sys/inotify.h>
    #include <dirent.h>
    #define PATH_SEP '/'
    #define OS_NAME "Linux"
    #define mkdir_do(path) mkdir(path, 0755)
    #define rmdir_do rmdir
    typedef pthread_mutex_t mutex_t;
    #define mutex_init(m)   pthread_mutex_init(m, NULL)
    #define mutex_lock(m)   pthread_mutex_lock(m)
    #define mutex_unlock(m) pthread_mutex_unlock(m)
    #define mutex_destroy(m) pthread_mutex_destroy(m)
    typedef pthread_t thread_t;
    #define thread_create(t, f, p)  (pthread_create(t, NULL, f, p) == 0)
    #define thread_join(t)          pthread_join(t, NULL)
    #define sleep_ms(ms)            usleep((ms) * 1000)
#endif

#include "sqlite3.h"

static sqlite3 *g_db = NULL;
static mutex_t g_db_mutex;
static volatile int g_watch_running = 0;
static char g_data_dir[4096] = {0};

/* 前置声明 */
static int get_native_arch(char *arch, size_t len);

static void mkdir_p(const char *dir) {
    char tmp[4096];
    strncpy(tmp, dir, sizeof(tmp) - 1);
    size_t len = strlen(tmp);
    if (len > 0 && (tmp[len-1] == '/' || tmp[len-1] == '\\')) tmp[len-1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            *p = '\0';
            mkdir_do(tmp);
            *p = PATH_SEP;
        }
    }
    mkdir_do(tmp);
}

static int blob_write(const char *path, const char *buf, size_t size) {
    sqlite3_stmt *stmt;
    const char *sql = "INSERT OR REPLACE INTO user_data(path, content) VALUES(?, ?)";
    if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -EIO;
    sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);
    sqlite3_bind_blob(stmt, 2, buf, size, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? (int)size : -EIO;
}

static int blob_delete(const char *path) {
    sqlite3_stmt *stmt;
    sqlite3_prepare_v2(g_db, "DELETE FROM user_data WHERE path=?", -1, &stmt, NULL);
    sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? 0 : -EIO;
}

static int sync_file_to_db(const char *rel_path, const char *full_path) {
    FILE *f = fopen(full_path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    char *buf = malloc(sz);
    if (!buf) { fclose(f); return -1; }
    fread(buf, 1, sz, f);
    fclose(f);
    mutex_lock(&g_db_mutex);
    sqlite3_exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
    int ret = blob_write(rel_path, buf, sz);
    if (ret >= 0) sqlite3_exec(g_db, "COMMIT", NULL, NULL, NULL);
    else sqlite3_exec(g_db, "ROLLBACK", NULL, NULL, NULL);
    mutex_unlock(&g_db_mutex);
    free(buf);
    return ret;
}

static int sync_delete_to_db(const char *rel_path) {
    mutex_lock(&g_db_mutex);
    sqlite3_exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
    int ret = blob_delete(rel_path);
    if (ret >= 0) sqlite3_exec(g_db, "COMMIT", NULL, NULL, NULL);
    else sqlite3_exec(g_db, "ROLLBACK", NULL, NULL, NULL);
    mutex_unlock(&g_db_mutex);
    return ret;
}

static void export_user_data(const char *data_dir) {
    sqlite3_stmt *stmt;
    sqlite3_prepare_v2(g_db, "SELECT path, content FROM user_data", -1, &stmt, NULL);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *rel = (const char*)sqlite3_column_text(stmt, 0);
        const void *blob = sqlite3_column_blob(stmt, 1);
        int len = sqlite3_column_bytes(stmt, 1);
        char full[8192];
        snprintf(full, sizeof(full), "%s%c%s", data_dir, PATH_SEP, rel);
        char *slash = strrchr(full, PATH_SEP);
        if (slash) {
            *slash = '\0';
            mkdir_p(full);
            *slash = PATH_SEP;
        }
        FILE *f = fopen(full, "wb");
        if (f) {
            fwrite(blob, 1, len, f);
            fclose(f);
        }
    }
    sqlite3_finalize(stmt);
}

static char* extract_binary(const char *entry, const char *os, const char *arch) {
    sqlite3_stmt *stmt;
    char pattern[512];
    snprintf(pattern, sizeof(pattern), "Binary/%s/%s/%s", arch, os, entry);
    if (sqlite3_prepare_v2(g_db, "SELECT content FROM binaries WHERE path=?", -1, &stmt, NULL) != SQLITE_OK)
        return NULL;
    sqlite3_bind_text(stmt, 1, pattern, -1, SQLITE_STATIC);
    if (sqlite3_step(stmt) != SQLITE_ROW) { sqlite3_finalize(stmt); return NULL; }
    const void *blob = sqlite3_column_blob(stmt, 0);
    int len = sqlite3_column_bytes(stmt, 0);
    char *tmp = NULL;
#ifdef _WIN32
    char tmpdir[MAX_PATH];
    GetTempPathA(sizeof(tmpdir), tmpdir);
    tmp = malloc(MAX_PATH);
    GetTempFileNameA(tmpdir, "solum", 0, tmp);
#else
    tmp = strdup("/tmp/solum-XXXXXX");
    int fd = mkstemp(tmp);
    if (fd >= 0) close(fd);
#endif
    if (tmp) {
        FILE *f = fopen(tmp, "wb");
        if (f) { fwrite(blob, 1, len, f); fclose(f); }
#ifndef _WIN32
        chmod(tmp, 0755);
#endif
    }
    sqlite3_finalize(stmt);
    return tmp;
}

static void final_sync_recursive(const char *base, const char *dir) {
#ifdef _WIN32
    char search[MAX_PATH];
    snprintf(search, sizeof(search), "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE hFind = FindFirstFileA(search, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
        char full[MAX_PATH], rel[MAX_PATH];
        snprintf(full, sizeof(full), "%s\\%s", dir, fd.cFileName);
        if (base[0] == '\0')
            snprintf(rel, sizeof(rel), "%s", fd.cFileName);
        else
            snprintf(rel, sizeof(rel), "%s\\%s", base, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            final_sync_recursive(rel, full);
        } else {
            sync_file_to_db(rel, full);
        }
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
#else
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        char full[8192], rel[4096];
        snprintf(full, sizeof(full), "%s/%s", dir, entry->d_name);
        if (base[0] == '\0')
            snprintf(rel, sizeof(rel), "%s", entry->d_name);
        else
            snprintf(rel, sizeof(rel), "%s/%s", base, entry->d_name);
        struct stat st;
        if (stat(full, &st) == -1) continue;
        if (S_ISDIR(st.st_mode)) {
            final_sync_recursive(rel, full);
        } else {
            sync_file_to_db(rel, full);
        }
    }
    closedir(d);
#endif
}

#ifdef _WIN32
static DWORD WINAPI watch_thread_proc(LPVOID param) {
    (void)param;
    HANDLE hDir = CreateFileA(g_data_dir, FILE_LIST_DIRECTORY,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    if (hDir == INVALID_HANDLE_VALUE) return 1;

    char buf[4096];
    DWORD bytesReturned;
    OVERLAPPED ol = {0};
    ol.hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);

    while (g_watch_running) {
        if (!ReadDirectoryChangesW(hDir, buf, sizeof(buf), TRUE,
                                   FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE,
                                   &bytesReturned, &ol, NULL)) {
            WaitForSingleObject(ol.hEvent, 100);
            continue;
        }
        DWORD dw = WaitForSingleObject(ol.hEvent, 1000);
        if (dw != WAIT_OBJECT_0) continue;

        DWORD offset = 0;
        for (;;) {
            FILE_NOTIFY_INFORMATION *fni = (FILE_NOTIFY_INFORMATION*)(buf + offset);
            char filename[512];
            int len = WideCharToMultiByte(CP_UTF8, 0, fni->FileName,
                                          fni->FileNameLength / sizeof(WCHAR),
                                          filename, sizeof(filename)-1, NULL, NULL);
            filename[len] = '\0';

            if (filename[0] == '\\') {
                memmove(filename, filename + 1, len); // len 已包含原来的 '\0'
            }

            char full[MAX_PATH];
            snprintf(full, sizeof(full), "%s\\%s", g_data_dir, filename);

            if (fni->Action == FILE_ACTION_ADDED || fni->Action == FILE_ACTION_MODIFIED)
                sync_file_to_db(filename, full);    // filename 即为 rel_path
            else if (fni->Action == FILE_ACTION_REMOVED)
                sync_delete_to_db(filename);

            if (fni->NextEntryOffset == 0) break;
            offset += fni->NextEntryOffset;
        }
    }

    CloseHandle(ol.hEvent);
    CloseHandle(hDir);
    return 0;
}
#else
static int inotify_fd = -1;

static void add_watch_recursive(const char *dir) {
    int wd = inotify_add_watch(inotify_fd, dir, IN_CLOSE_WRITE | IN_CREATE | IN_DELETE |
                                IN_MOVED_FROM | IN_MOVED_TO);
    if (wd < 0) return;

    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char path[4096];
        snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name);
        struct stat st;
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
            add_watch_recursive(path);
    }
    closedir(d);
}

static void* watch_thread_proc(void *param) {
    (void)param;
    inotify_fd = inotify_init();
    if (inotify_fd < 0) return NULL;

    add_watch_recursive(g_data_dir);

    char buf[4096];
    while (g_watch_running) {
        int len = read(inotify_fd, buf, sizeof(buf));
        if (len < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int i = 0;
        while (i < len) {
            struct inotify_event *event = (struct inotify_event*)(buf + i);
            if (event->len) {
                char full[8192];
                snprintf(full, sizeof(full), "%s/%s", g_data_dir, event->name);

                const char *rel = full + strlen(g_data_dir);
                while (*rel == '/') rel++;

                if (event->mask & (IN_CREATE | IN_MOVED_TO)) {
                    struct stat st;
                    if (stat(full, &st) == 0 && S_ISDIR(st.st_mode))
                        add_watch_recursive(full);
                }

                if (event->mask & (IN_CLOSE_WRITE | IN_CREATE | IN_MOVED_TO))
                    sync_file_to_db(rel, full);
                else if (event->mask & (IN_DELETE | IN_MOVED_FROM))
                    sync_delete_to_db(rel);
            }
            i += sizeof(struct inotify_event) + event->len;
        }
    }
    close(inotify_fd);
    return NULL;
}
#endif

#ifdef _WIN32
static void rmtree(const char *path) {
    char search[MAX_PATH];
    snprintf(search, sizeof(search), "%s\\*", path);
    WIN32_FIND_DATAA fd;
    HANDLE hFind = FindFirstFileA(search, &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        DeleteFileA(path);
        return;
    }
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0)
            continue;
        char full[MAX_PATH];
        snprintf(full, sizeof(full), "%s\\%s", path, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            rmtree(full);
        else
            DeleteFileA(full);
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
    RemoveDirectoryA(path);
}
#endif

static int launch_app(const char *app_path) {
    if (sqlite3_open_v2(app_path, &g_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK) return 1;
    sqlite3_exec(g_db, "PRAGMA journal_mode=WAL", NULL, NULL, NULL);
    sqlite3_exec(g_db, "PRAGMA synchronous=NORMAL", NULL, NULL, NULL);

    char arch[32];
    if (get_native_arch(arch, sizeof(arch)) != 0) { sqlite3_close(g_db); return 1; }
#ifdef _WIN32
    const char *os = "Windows";
#else
    const char *os = "Linux";
#endif
    char plat_key[64];
    snprintf(plat_key, sizeof(plat_key), "entry:%s/%s", arch, os);
    sqlite3_stmt *stmt;
    char entry[256] = {0};
    sqlite3_prepare_v2(g_db, "SELECT value FROM meta WHERE key=?", -1, &stmt, NULL);
    sqlite3_bind_text(stmt, 1, plat_key, -1, SQLITE_STATIC);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *v = (const char*)sqlite3_column_text(stmt, 0);
        if (v) strncpy(entry, v, sizeof(entry)-1);
    }
    sqlite3_finalize(stmt);
    if (entry[0] == '\0') {
        sqlite3_prepare_v2(g_db, "SELECT value FROM meta WHERE key='entry'", -1, &stmt, NULL);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *v = (const char*)sqlite3_column_text(stmt, 0);
            if (v) strncpy(entry, v, sizeof(entry)-1);
        }
        sqlite3_finalize(stmt);
    }
    if (entry[0] == '\0') { sqlite3_close(g_db); return 1; }

    char *tmp_exe = extract_binary(entry, os, arch);
    if (!tmp_exe) { sqlite3_close(g_db); return 1; }

#ifdef _WIN32
    char tmp_base[MAX_PATH];
    GetTempPathA(sizeof(tmp_base), tmp_base);
    snprintf(g_data_dir, sizeof(g_data_dir), "%ssolum_data_%u\\", tmp_base, GetCurrentProcessId());
#else
    snprintf(g_data_dir, sizeof(g_data_dir), "/tmp/solum_data_%d/", getpid());
#endif
    mkdir_p(g_data_dir);
    export_user_data(g_data_dir);

#ifdef _WIN32
    SetEnvironmentVariableA("HOME", g_data_dir);
    SetEnvironmentVariableA("USERPROFILE", g_data_dir);
#else
    setenv("HOME", g_data_dir, 1);
    setenv("PWD", g_data_dir, 1);
#endif

    g_watch_running = 1;
    thread_t watch_thread;
    if (!thread_create(&watch_thread, watch_thread_proc, NULL)) g_watch_running = 0;

    int exit_code = 1;
#ifdef _WIN32
    STARTUPINFOA si = { sizeof(si) };
    PROCESS_INFORMATION pi;
    char cmdline[8192] = "\"";
    strcat(cmdline, tmp_exe);
    strcat(cmdline, "\"");
    if (CreateProcessA(NULL, cmdline, NULL, NULL, FALSE, CREATE_NEW_CONSOLE, NULL,
                       g_data_dir, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code; GetExitCodeProcess(pi.hProcess, &code);
        exit_code = (int)code;
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    }
#else
    pid_t pid = fork();
    if (pid == 0) {
        chdir(g_data_dir);
        setenv("HOME", g_data_dir, 1);
        setenv("PWD", g_data_dir, 1);

        int extra = argc - 2; 
        char **new_argv = malloc(sizeof(char*) * (2 + extra + 1));
        new_argv[0] = tmp_exe;
        for (int i = 0; i < extra; i++)
            new_argv[1 + i] = argv[2 + i];
        new_argv[1 + extra] = NULL;

        execv(tmp_exe, new_argv);
        free(new_argv);
        _exit(1);
    } else if (pid > 0) {
        int status;
        waitpid(pid, &status, 0);
        exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    }
#endif

    g_watch_running = 0;
    thread_join(watch_thread);

    final_sync_recursive("", g_data_dir);

    free(tmp_exe);
    sqlite3_close(g_db);

#ifdef _WIN32
    rmtree(g_data_dir);
#else
    char rm_cmd[8192];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf \"%s\"", g_data_dir);
    system(rm_cmd);
#endif
    return exit_code;
}

static int get_native_arch(char *arch, size_t len) {
#ifdef _WIN32
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    switch (si.wProcessorArchitecture) {
        case PROCESSOR_ARCHITECTURE_AMD64: strncpy(arch, "x86_64", len); break;
        case PROCESSOR_ARCHITECTURE_ARM64: strncpy(arch, "aarch64", len); break;
        default: return -1;
    }
    return 0;
#else
    struct utsname u;
    if (uname(&u) != 0) return -1;
    if (strcmp(u.machine, "x86_64") == 0) strncpy(arch, "x86_64", len);
    else if (strcmp(u.machine, "aarch64") == 0) strncpy(arch, "aarch64", len);
    else return -1;
    return 0;
#endif
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: Arca <file.app>\n");
        return 1;
    }
#ifdef _WIN32
    char full[MAX_PATH];
    GetFullPathNameA(argv[1], sizeof(full), full, NULL);
#else
    char full[8192];
    if (realpath(argv[1], full) == NULL) {
        perror("realpath");
        return 1;
    }
#endif
    mutex_init(&g_db_mutex);
    int ret = launch_app(full);
    mutex_destroy(&g_db_mutex);
    return ret;
}