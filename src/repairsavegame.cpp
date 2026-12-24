// RepairSaveGame: garage cars whose picture can't be found get a new one.
//
// A garage car's picture is named in PlayerDatabase's Career_Garage.Thumbnail: "CS:GarageThumbnail_<car>_<date>", a
// save container with smallThumb.png and bigThumb.png. When the container is gone (a save restored from a backup made
// before the picture, one Azimuth lost) or isn't one Azimuth reads (imported from Xbox cloud saves: "<name>,savedgame"),
// the game's car tiles are blank. This mod:
//   - sees each picture name the game looks up (game+0x26E290, name -> file) and checks the container on disk;
//   - for a missing one, has the game look up the car's stock picture instead (its Data_Car.Thumbnail), so the tile
//     isn't blank;
//   - and has the game make the car a new picture, as it does after a paint job: Garage::GetCar (game+0x2DADD0), the
//     garage thumbnail task (game+0x2E1E10, GarageThumbnailAsyncSaveTask), run on a save-task runner of the mod's own
//     (game+0x33B660 made, +0x33ECF0 tasks added, +0x351D50 stepped each frame, +0x347A00 done). The task renders the
//     car, writes a new container and points the car's Thumbnail at it; the game saves that with the profile.
// One car at a time, stepped from the car pages' update (game+0xCAE2D0) on the UI thread, where the game's own
// "Saving" pop-up runs the same tasks.
#include "fh2mod.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

const FH2ModApi* g_api = nullptr;
FH2Mod* g_mod          = nullptr;
char* g_base           = nullptr;

void logf(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    g_api->log(g_mod, buf);
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

// ---- The game's std::string (MSVC x64): 16 bytes inline or a pointer, size at +0x10, capacity at +0x18 ----------
struct GameString {
    union {
        char inline_buf[16];
        char* ptr;
    };
    uint64_t size;
    uint64_t cap;
};
static_assert(sizeof(GameString) == 32);

// Copies a game string's text into buf ("" if it can't be read).
void copy_str(const void* str, char* buf, size_t bufsize) {
    buf[0] = 0;
    __try {
        const auto* s = static_cast<const GameString*>(str);
        const char* t = s->cap >= 16 ? s->ptr : s->inline_buf;
        size_t n      = s->size;
        if (n >= bufsize) n = bufsize - 1;
        std::memcpy(buf, t, n);
        buf[n] = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { buf[0] = 0; }
}

// A game string over text the mod owns, for the game to read only (never to free or grow).
struct BorrowedString {
    GameString s{};
    std::string text;
    explicit BorrowedString(const std::string& t) : text(t) {
        text.reserve(32);   // out of line, so the pointer stays put
        s.ptr  = text.data();
        s.size = text.size();
        s.cap  = text.capacity() < 16 ? 16 : text.capacity();
    }
};

// ---- SQLite (Windows' own winsqlite3.dll), read only ------------------------------------------------------------
struct Sqlite {
    using OpenFn     = int (*)(const char*, void**, int, const char*);
    using PrepareFn  = int (*)(void*, const char*, int, void**, const char**);
    using StepFn     = int (*)(void*);
    using ColIntFn   = int (*)(void*, int);
    using ColTextFn  = const unsigned char* (*)(void*, int);
    using FinalizeFn = int (*)(void*);
    using CloseFn    = int (*)(void*);
    OpenFn open         = nullptr;
    PrepareFn prepare   = nullptr;
    StepFn step         = nullptr;
    ColIntFn col_int    = nullptr;
    ColTextFn col_text  = nullptr;
    FinalizeFn finalize = nullptr;
    CloseFn close       = nullptr;
    bool load() {
        HMODULE m = LoadLibraryW(L"winsqlite3.dll");
        if (!m) return false;
        open     = reinterpret_cast<OpenFn>(GetProcAddress(m, "sqlite3_open_v2"));
        prepare  = reinterpret_cast<PrepareFn>(GetProcAddress(m, "sqlite3_prepare_v2"));
        step     = reinterpret_cast<StepFn>(GetProcAddress(m, "sqlite3_step"));
        col_int  = reinterpret_cast<ColIntFn>(GetProcAddress(m, "sqlite3_column_int"));
        col_text = reinterpret_cast<ColTextFn>(GetProcAddress(m, "sqlite3_column_text"));
        finalize = reinterpret_cast<FinalizeFn>(GetProcAddress(m, "sqlite3_finalize"));
        close    = reinterpret_cast<CloseFn>(GetProcAddress(m, "sqlite3_close"));
        return open && prepare && step && col_int && col_text && finalize && close;
    }
    // Each row of `sql` on the database at `path` (opened read only), as (int column 0, text column 1).
    template <class F> bool query(const std::wstring& path, const char* sql, F&& row) {
        void* db            = nullptr;
        const std::string p = narrow(path);
        if (open(p.c_str(), &db, 0x1 /* SQLITE_OPEN_READONLY */, nullptr) != 0) {
            if (db) close(db);
            return false;
        }
        void* st = nullptr;
        const bool ok = prepare(db, sql, -1, &st, nullptr) == 0;
        if (ok) {
            while (step(st) == 100 /* SQLITE_ROW */) {
                const unsigned char* t = col_text(st, 1);
                row(col_int(st, 0), t ? reinterpret_cast<const char*>(t) : "");
            }
            finalize(st);
        }
        close(db);
        return ok;
    }
};
Sqlite g_sql;
bool g_sql_ok = false;

// ---- The saves on disk ------------------------------------------------------------------------------------------
std::wstring g_saves;   // <azimuth>\data\titles\1A96545B\saves

// The player folders under the saves (player-1...).
std::vector<std::wstring> player_dirs() {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_saves + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.') out.push_back(g_saves + L"\\" + fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

bool is_png(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    unsigned char sig[8] = {};
    DWORD got            = 0;
    const BOOL ok        = ReadFile(f, sig, 8, &got, nullptr);
    CloseHandle(f);
    static const unsigned char kPng[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    return ok && got == 8 && std::memcmp(sig, kPng, 8) == 0;
}

// True if Azimuth has the container `name` with a readable smallThumb.png: <player>\<name>\revisions\<n>\data\.
bool container_ok(const std::string& name) {
    const std::wstring w = widen(name);
    for (const std::wstring& player : player_dirs()) {
        const std::wstring revs = player + L"\\" + w + L"\\revisions";
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((revs + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        bool ok = false;
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.' &&
                is_png(revs + L"\\" + fd.cFileName + L"\\data\\smallThumb.png"))
                ok = true;
        } while (!ok && FindNextFileW(h, &fd));
        FindClose(h);
        if (ok) return true;
    }
    return false;
}

// The newest PlayerDatabase under the saves' profile folders (User_*: Azimuth's revisions, or an imported
// "User_<id>,savedgame" folder).
std::wstring newest_player_db() {
    std::wstring best;
    FILETIME best_t{};
    std::vector<std::pair<std::wstring, int>> stack = {{g_saves, 0}};
    while (!stack.empty()) {
        const auto [dir, depth] = stack.back();
        stack.pop_back();
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.cFileName[0] == L'.') continue;
            const std::wstring p = dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                // saves\player-N\User_*\revisions\<n>\data
                if (depth == 0 || (depth == 1 && std::wcsncmp(fd.cFileName, L"User_", 5) == 0) || (depth >= 2 && depth < 5))
                    stack.push_back({p, depth + 1});
            } else if (depth >= 2 && _wcsicmp(fd.cFileName, L"PlayerDatabase") == 0 &&
                       CompareFileTime(&fd.ftLastWriteTime, &best_t) > 0) {
                best   = p;
                best_t = fd.ftLastWriteTime;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return best;
}

// A copy of PlayerDatabase without its 8-byte header ("ssmc" and a size), as a plain SQLite file in %TEMP%.
std::wstring plain_copy(const std::wstring& db) {
    HANDLE f = CreateFileW(db.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    std::vector<char> data(static_cast<size_t>(size.QuadPart));
    DWORD got     = 0;
    const BOOL ok = !data.empty() && ReadFile(f, data.data(), static_cast<DWORD>(data.size()), &got, nullptr);
    CloseHandle(f);
    if (!ok || got < 16 || std::memcmp(data.data(), "ssmc", 4) != 0) return {};
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring out = std::wstring(tmp) + L"RepairSaveGame-PlayerDatabase.sqlite";
    HANDLE o               = CreateFileW(out.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (o == INVALID_HANDLE_VALUE) return {};
    DWORD wrote  = 0;
    const BOOL w = WriteFile(o, data.data() + 8, got - 8, &wrote, nullptr);
    CloseHandle(o);
    return w && wrote == got - 8 ? out : std::wstring();
}

// ---- What's known --------------------------------------------------------------------------------------------------
CRITICAL_SECTION g_lock;
std::map<std::string, bool> g_checked;    // container name -> it's fine
std::map<std::string, int> g_garage_of;   // "CS:<container>" -> garage id (from PlayerDatabase)
std::map<std::string, int> g_car_of;      // "CS:<container>" -> car id
std::map<int, std::string> g_stock;       // car id -> its stock picture (Data_Car.Thumbnail)
std::deque<int> g_queue;                  // garage ids to make a picture for
std::set<int> g_tried;                    // garage ids asked for this session (once each)
bool g_db_read = false;

void read_databases() {
    if (g_db_read) return;
    g_db_read = true;
    if (!g_sql_ok) return;
    const std::wstring db = newest_player_db(), copy = db.empty() ? db : plain_copy(db);
    if (copy.empty()) {
        logf("couldn't read the profile's PlayerDatabase (%s); missing pictures are only shown as the stock ones",
             db.empty() ? "not found" : narrow(db).c_str());
    } else {
        int rows = 0;
        g_sql.query(copy, "SELECT Id, Thumbnail || '|' || CarId FROM Career_Garage", [&](int id, const char* t) {
            const std::string s = t;
            const size_t bar    = s.rfind('|');
            if (bar == std::string::npos) return;
            const std::string name = s.substr(0, bar);
            g_garage_of[name]      = id;
            g_car_of[name]         = std::atoi(s.c_str() + bar + 1);
            ++rows;
        });
        DeleteFileW(copy.c_str());
        logf("garage: %d cars in %s", rows, narrow(db).c_str());
    }
    const std::wstring gamedb = std::wstring(g_api->game_dir) + L"\\media\\stripped\\gamedbRC.slt";
    g_sql.query(gamedb, "SELECT Id, Thumbnail FROM Data_Car", [&](int id, const char* t) { g_stock[id] = t; });
    logf("stock pictures: %zu cars", g_stock.size());
}

// The car id in "GarageThumbnail_<car>_<date>" (for a car not in the database read), or -1.
int car_in_name(const std::string& name) {
    const size_t a = name.find("GarageThumbnail_");
    return a == std::string::npos ? -1 : std::atoi(name.c_str() + a + 16);
}

// ---- The game ------------------------------------------------------------------------------------------------------
using ResolveFn     = void* (*)(void* out, void* name, int kind);
ResolveFn o_resolve = nullptr;

// game+0x26E290: the file to load for a picture name (out string, name, kind: 0 big, 1 small).
void* d_resolve(void* out, void* name, int kind) {
    char buf[300];
    copy_str(name, buf, sizeof buf);
    if (std::strncmp(buf, "CS:", 3) != 0) return o_resolve(out, name, kind);
    const std::string cs = buf + 3, key = buf;
    std::string stock;
    EnterCriticalSection(&g_lock);
    read_databases();
    auto it = g_checked.find(cs);
    if (it == g_checked.end()) {
        it = g_checked.emplace(cs, container_ok(cs)).first;
        if (!it->second) {
            const auto g = g_garage_of.find(key);
            if (g == g_garage_of.end()) {
                logf("missing picture %s: not in the garage read from the save (a car added this session?)", cs.c_str());
            } else if (g_tried.insert(g->second).second) {
                g_queue.push_back(g->second);
                logf("missing picture %s (garage car %d): a new one will be made", cs.c_str(), g->second);
            }
        }
    }
    if (!it->second) {
        const auto c  = g_car_of.find(key);
        const int car = c != g_car_of.end() ? c->second : car_in_name(cs);
        const auto s  = g_stock.find(car);
        if (s != g_stock.end()) stock = s->second;
    }
    LeaveCriticalSection(&g_lock);
    if (stock.empty()) return o_resolve(out, name, kind);
    BorrowedString s(stock);   // the car's stock picture meanwhile
    return o_resolve(out, &s.s, kind);
}

void release(void* o) {
    if (o) (*reinterpret_cast<void (***)(void*)>(o))[3](o);   // vfunc 0x18
}

// The current profile's garage (ProfileManager -> vfunc 0x50 -> vfunc 0xD8), or null.
void* garage() {
    void* manager = *reinterpret_cast<void**>(g_base + 0x327277 + 0x318CBA1);
    if (!manager) return nullptr;
    void* profile = (*reinterpret_cast<void* (***)(void*)>(manager))[0x50 / 8](manager);
    if (!profile) return nullptr;
    return (*reinterpret_cast<void* (***)(void*)>(profile))[0xD8 / 8](profile);
}

struct TaskVector {   // std::vector<Task*>
    void** begin = nullptr;
    void** end   = nullptr;
    void** cap   = nullptr;
};

void* g_runner      = nullptr;   // the mod's save-task runner (0x90 bytes; more kept)
int g_running       = -1;        // the garage id whose picture is being made
DWORD g_started     = 0;
volatile bool g_off = false;     // something went wrong: no more pictures this session

// The picture renderer, as the game's "Saving" pop-up (game+0xE10C20) drives it: the render state ([game+0x34ABA60],
// resolved by game+0x13F0EC0) is idle at 5; the thumbnail manager ([game+0x34AF4B8]) renders while its +0xA0 is set,
// switched on with game+0x2CE0C0 and off again with game+0xE1F6D0. Without it the task saves the stock texture.
enum class Phase { Idle, Starting, Running, Stopping };
Phase g_phase       = Phase::Idle;
bool g_we_enabled   = false;   // the mod switched the renderer on (so it switches it off)
DWORD g_phase_since = 0;

void* render_state() {
    void* h = *reinterpret_cast<void**>(g_base + 0x34ABA60);
    return h ? reinterpret_cast<void* (*)(void*)>(g_base + 0x13F0EC0)(h) : nullptr;
}
bool render_idle() {
    void* r = render_state();
    return r && *reinterpret_cast<int*>(static_cast<char*>(r) + 0x24) == 5;
}
unsigned char* renderer_on_flag() {
    char* m = *reinterpret_cast<char**>(g_base + 0x34AF4B8);
    return m ? reinterpret_cast<unsigned char*>(m + 0xA0) : nullptr;
}

// Starts making garage car `id`'s picture. False if it couldn't.
bool start(int id) {
    void* g = garage();
    if (!g) return false;
    void* car = nullptr;
    reinterpret_cast<void* (*)(void*, void**, int, bool)>(g_base + 0x2DADD0)(g, &car, id, false);   // Garage::GetCar
    if (!car) {
        logf("garage car %d: the game didn't load it", id);
        return false;
    }
    const int got = *reinterpret_cast<int*>(static_cast<char*>(car) + 0x2BC);
    if (got != id) {
        logf("garage car %d: the game loaded garage car %d instead; skipped", id, got);
        release(car);
        return false;
    }
    TaskVector tasks;
    void* ref = car;   // the thumbnail task's maker takes this reference
    reinterpret_cast<void* (*)(TaskVector*, void**)>(g_base + 0x2E1E10)(&tasks, &ref);
    const size_t n = static_cast<size_t>(tasks.end - tasks.begin);
    if (n) reinterpret_cast<void (*)(void*, TaskVector*)>(g_base + 0x33ECF0)(g_runner, &tasks);
    for (void** t = tasks.begin; t != tasks.end; ++t) release(*t);
    if (tasks.begin) reinterpret_cast<void (*)(void*)>(g_base + 0x31C7B0)(tasks.begin);   // the game's free
    if (!n) {
        logf("garage car %d: the game made no picture task", id);
        return false;
    }
    logf("garage car %d: making its picture", id);
    return true;
}

int next_queued() {
    int id = -1;
    EnterCriticalSection(&g_lock);
    if (!g_queue.empty()) id = g_queue.front(), g_queue.pop_front();
    LeaveCriticalSection(&g_lock);
    return id;
}
bool queue_empty() {
    EnterCriticalSection(&g_lock);
    const bool e = g_queue.empty();
    LeaveCriticalSection(&g_lock);
    return e;
}

// Starts the next queued car that the game will make a picture task for. False if none.
bool start_next() {
    for (int id = next_queued(); id >= 0; id = next_queued())
        if (start(id)) {
            g_running = id, g_started = GetTickCount();
            return true;
        }
    return false;
}

void step_safe() {
    __try {
        if (!g_runner) {
            g_runner = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 0x400);
            if (!g_runner) {
                g_off = true;
                return;
            }
            reinterpret_cast<void* (*)(void*)>(g_base + 0x33B660)(g_runner);
        }
        const DWORD now = GetTickCount();
        switch (g_phase) {
            case Phase::Idle: {
                if (queue_empty() || !render_idle()) return;
                unsigned char* on = renderer_on_flag();
                if (!on) return;
                g_we_enabled = !*on;
                if (g_we_enabled) {
                    *on = 1;
                    reinterpret_cast<void (*)(void*)>(g_base + 0x2CE0C0)(render_state());
                }
                g_phase = Phase::Starting, g_phase_since = now;
                return;
            }
            case Phase::Starting:
                if (!render_idle()) {
                    if (now - g_phase_since > 30000) logf("the picture renderer didn't start; trying later"), g_phase = Phase::Stopping;
                    return;
                }
                g_phase = start_next() ? Phase::Running : Phase::Stopping;
                return;
            case Phase::Running:
                reinterpret_cast<void (*)(void*)>(g_base + 0x351D50)(g_runner);
                if (reinterpret_cast<bool (*)(void*)>(g_base + 0x347A00)(g_runner)) {
                    logf("garage car %d: picture made (%lu ms)", g_running, now - g_started);
                    g_running = -1;
                    if (!start_next()) g_phase = Phase::Stopping;
                } else if (now - g_started > 60000) {
                    logf("garage car %d: no picture after a minute; the rest are left for next time", g_running);
                    g_off = true;
                }
                return;
            case Phase::Stopping:
                if (g_we_enabled) reinterpret_cast<void (*)(void*)>(g_base + 0xE1F6D0)(nullptr);   // renderer off
                g_we_enabled = false;
                g_phase      = Phase::Idle;
                return;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        logf("making a picture crashed (garage car %d); no more pictures this session", g_running);
        g_off = true;
    }
}

// game+0xCAE2D0: the car pages' update, once a frame while one is open (UI thread).
using PageUpdateFn         = void (*)(void* page);
PageUpdateFn o_page_update = nullptr;
void d_page_update(void* page) {
    o_page_update(page);
    if (!g_off) step_safe();
}

DWORD WINAPI hook_thread(LPVOID) {
    g_base = static_cast<char*>(g_api->wait_for_code(0xFFFFFFFFu));
    if (!g_base) return 0;
    FH2Hook* a = g_api->hook_function(g_mod, "picture name -> file (missing garage pictures)", g_base + 0x26E290,
                                      reinterpret_cast<void*>(&d_resolve), reinterpret_cast<void**>(&o_resolve));
    FH2Hook* b = g_api->hook_function(g_mod, "car pages' update (making new pictures)", g_base + 0xCAE2D0,
                                      reinterpret_cast<void*>(&d_page_update), reinterpret_cast<void**>(&o_page_update));
    if (!a || !b) {
        logf("couldn't hook the game; missing car pictures stay blank");
        return 0;
    }
    g_api->enable_hooks(g_mod, a);
    g_api->enable_hooks(g_mod, b);
    return 0;
}

} // namespace

FH2MOD_EXPORT int fh2mod_init(const FH2ModApi* api) {
    if (api->api_version < 7) return 1;
    g_api = api;
    FH2ModInfo info{};
    info.size             = sizeof info;
    info.name             = "RepairSaveGame";
    info.version          = REPAIRSAVEGAME_VERSION;
    info.github_repo      = "qiangqiang101/FH2-RepairSaveGame";
    info.platform_version = FH2MOD_PLATFORM_VERSION;
    info.check_updates    = 1;
    info.description      = "Garage cars whose picture is missing (blank in My Cars) get a new one.";
    g_mod                 = api->register_mod(&info);
    if (!g_mod) return 1;
    InitializeCriticalSection(&g_lock);
    g_saves  = std::wstring(api->azimuth_dir) + L"\\data\\titles\\1A96545B\\saves";
    g_sql_ok = g_sql.load();
    if (!g_sql_ok) logf("winsqlite3.dll isn't there; missing pictures can't be matched to their cars");
    if (HANDLE t = CreateThread(nullptr, 0, hook_thread, nullptr, 0, nullptr)) CloseHandle(t);
    return 0;
}
