#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define IMGUI_DEFINE_MATH_OPERATORS
#include <windows.h>
#include <winioctl.h>
#include <shellapi.h>
#include <commdlg.h>
#include <d3d11.h>
#include <dwmapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"

#ifdef _MSC_VER
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#endif

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

typedef unsigned long long u64;
typedef unsigned int u32;

struct Lock
{
    CRITICAL_SECTION cs;
    Lock() { InitializeCriticalSection(&cs); }
    ~Lock() { DeleteCriticalSection(&cs); }
    void lock() { EnterCriticalSection(&cs); }
    void unlock() { LeaveCriticalSection(&cs); }
};
struct Guard
{
    Lock& l;
    explicit Guard(Lock& x) : l(x) { l.lock(); }
    ~Guard() { l.unlock(); }
};

static DWORD WINAPI ThreadThunk(LPVOID p)
{
    std::function<void()>* f = (std::function<void()>*)p;
    (*f)();
    delete f;
    return 0;
}
static void RunAsync(std::function<void()> fn)
{
    std::function<void()>* f = new std::function<void()>(std::move(fn));
    HANDLE h = CreateThread(nullptr, 0, ThreadThunk, f, 0, nullptr);
    if (h) CloseHandle(h); else delete f;
}

static std::string Narrow(const std::wstring& w)
{
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring Widen(const std::string& s)
{
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
static std::string Lower(std::string s)
{
    for (size_t i = 0; i < s.size(); ++i)
        if (s[i] >= 'A' && s[i] <= 'Z') s[i] = (char)(s[i] + 32);
    return s;
}
static inline uint16_t R16(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t R32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline u64      R64(const uint8_t* p) { u64 v; memcpy(&v, p, 8); return v; }

static int Clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static std::string Hex64(u64 v) { char b[24]; snprintf(b, sizeof(b), "0x%016llX", v); return b; }
static std::string FmtNum(u64 v)
{
    std::string s = std::to_string(v);
    for (int i = (int)s.size() - 3; i > 0; i -= 3) s.insert((size_t)i, ",");
    return s;
}
static std::string FmtBytes(u64 b)
{
    char t[48];
    if (b >= (1ULL << 30))      snprintf(t, sizeof(t), "%.2f GB", b / 1073741824.0);
    else if (b >= (1ULL << 20)) snprintf(t, sizeof(t), "%.1f MB", b / 1048576.0);
    else if (b >= 1024)         snprintf(t, sizeof(t), "%.1f KB", b / 1024.0);
    else                        snprintf(t, sizeof(t), "%llu B", b);
    return t;
}

static void EnablePrivilege(const wchar_t* name)
{
    HANDLE t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) return;
    TOKEN_PRIVILEGES tp;
    tp.PrivilegeCount = 1;
    if (LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid))
    {
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        AdjustTokenPrivileges(t, FALSE, &tp, 0, nullptr, nullptr);
    }
    CloseHandle(t);
}

static u64 NowFt()
{
    FILETIME f;
    GetSystemTimeAsFileTime(&f);
    return ((u64)f.dwHighDateTime << 32) | f.dwLowDateTime;
}

static const u64 kFtMin = 125911584000000000ULL;
static const u64 kFtMax = 163260000000000000ULL;
static bool PlausibleFt(u64 ft) { return ft >= kFtMin && ft <= kFtMax; }

struct Settings
{
    int  zoneMode = 0;
    int  clockMode = 1;
    int  dateFmt = 0;
    int  precision = 1;
    bool showZone = false;
    int  reasonStyle = 0;
    int  density = 1;
    int  uiScalePct = 100;
    int  accentIdx = 0;
    unsigned customRgb = 0x4C8DFF;
    bool zebra = true;
    bool showFilters = true;
    bool colUsn = true, colTime = true, colReason = true, colAttr = true, colFrn = true;
    bool colParent = false, colSrc = false, colSec = false;
    bool combinePath = false;
    int colOrder[11];
    Settings()
    {
        static const int d[11] = { 0, 1, 2, 3, 4, 10, 5, 6, 7, 8, 9 };
        for (int i = 0; i < 11; ++i) colOrder[i] = d[i];
    }
};
static Settings g_set;
static bool g_themeDirty = true;

static const char* kMonT[12] = { "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec" };

static int LocalOffsetSec(u64 ft)
{
    u64 trunc = ft - (ft % 10000000ULL);
    FILETIME f;
    f.dwLowDateTime = (DWORD)(trunc & 0xFFFFFFFFu);
    f.dwHighDateTime = (DWORD)(trunc >> 32);
    SYSTEMTIME u, l;
    if (!FileTimeToSystemTime(&f, &u)) return 0;
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &u, &l)) return 0;
    FILETIME lf;
    if (!SystemTimeToFileTime(&l, &lf)) return 0;
    u64 a = ((u64)lf.dwHighDateTime << 32) | lf.dwLowDateTime;
    return (int)(((long long)a - (long long)trunc) / 10000000LL);
}

static std::string FmtTime(u64 ft)
{
    if (ft == 0) return "-";
    int off = g_set.zoneMode == 1 ? LocalOffsetSec(ft) : 0;
    long long shifted = (long long)ft + (long long)off * 10000000LL;
    if (shifted < 0) shifted = 0;
    FILETIME f;
    f.dwLowDateTime = (DWORD)((u64)shifted & 0xFFFFFFFFu);
    f.dwHighDateTime = (DWORD)((u64)shifted >> 32);
    SYSTEMTIME s;
    if (!FileTimeToSystemTime(&f, &s)) return "-";
    int mi = (s.wMonth >= 1 && s.wMonth <= 12) ? s.wMonth - 1 : 0;
    u64 frac = (u64)shifted % 10000000ULL;

    char date[48], tm[64];
    switch (g_set.dateFmt)
    {
    case 1:  snprintf(date, sizeof(date), "%02d/%02d/%04d", s.wMonth, s.wDay, s.wYear); break;
    case 2:  snprintf(date, sizeof(date), "%02d/%02d/%04d", s.wDay, s.wMonth, s.wYear); break;
    case 3:  snprintf(date, sizeof(date), "%02d %s %04d", s.wDay, kMonT[mi], s.wYear); break;
    default: snprintf(date, sizeof(date), "%04d-%02d-%02d", s.wYear, s.wMonth, s.wDay); break;
    }
    int h = s.wHour;
    const char* ampm = "";
    if (g_set.clockMode == 0)
    {
        ampm = h >= 12 ? " PM" : " AM";
        h %= 12;
        if (h == 0) h = 12;
    }
    int n = snprintf(tm, sizeof(tm), "%02d:%02d:%02d", h, s.wMinute, s.wSecond);
    if (g_set.precision == 1) n += snprintf(tm + n, sizeof(tm) - n, ".%03d", (int)(frac / 10000ULL));
    else if (g_set.precision == 2) n += snprintf(tm + n, sizeof(tm) - n, ".%07llu", frac);
    snprintf(tm + n, sizeof(tm) - n, "%s", ampm);

    std::string r = std::string(date) + "  " + tm;
    if (g_set.showZone)
    {
        if (off == 0) r += "  UTC";
        else
        {
            int m = std::abs(off) / 60;
            char z[24];
            snprintf(z, sizeof(z), "  UTC%c%02d:%02d", off < 0 ? '-' : '+', m / 60, m % 60);
            r += z;
        }
    }
    return r;
}

static std::string FmtIso(u64 ft)
{
    FILETIME f;
    f.dwLowDateTime = (DWORD)(ft & 0xFFFFFFFFu);
    f.dwHighDateTime = (DWORD)(ft >> 32);
    SYSTEMTIME s;
    if (!FileTimeToSystemTime(&f, &s)) return "";
    char b[64];
    snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d:%02d.%07llu", s.wYear, s.wMonth, s.wDay, s.wHour, s.wMinute, s.wSecond,
             ft % 10000000ULL);
    return b;
}

static std::string FmtSpan(u64 d100ns)
{
    u64 s = d100ns / 10000000ULL;
    char b[64];
    if (s < 60)         snprintf(b, sizeof(b), "%llus", s);
    else if (s < 3600)  snprintf(b, sizeof(b), "%llum %llus", s / 60, s % 60);
    else if (s < 86400) snprintf(b, sizeof(b), "%lluh %llum", s / 3600, (s % 3600) / 60);
    else                snprintf(b, sizeof(b), "%llud %lluh", s / 86400, (s % 86400) / 3600);
    return b;
}

static bool ParseTimeInput(const char* s, u64& ft)
{
    int Y = 0, M = 0, D = 0, h = 0, m = 0, sec = 0;
    int n = sscanf(s, "%d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &m, &sec);
    if (n < 3) return false;
    SYSTEMTIME st;
    memset(&st, 0, sizeof(st));
    st.wYear = (WORD)Y; st.wMonth = (WORD)M; st.wDay = (WORD)D; st.wHour = (WORD)h; st.wMinute = (WORD)m; st.wSecond = (WORD)sec;
    SYSTEMTIME u = st;
    if (g_set.zoneMode == 1 && !TzSpecificLocalTimeToSystemTime(nullptr, &st, &u)) return false;
    FILETIME f;
    if (!SystemTimeToFileTime(&u, &f)) return false;
    ft = ((u64)f.dwHighDateTime << 32) | f.dwLowDateTime;
    return true;
}

struct FlagDef { u32 mask; const char* name; const char* label; const char* desc; };

static const FlagDef kReason[] =
{
    { 0x00000001u, "DATA_OVERWRITE",              "Data overwrite",        "Data in the file or directory was overwritten." },
    { 0x00000002u, "DATA_EXTEND",                 "Data extend",           "The file or directory was extended (data added)." },
    { 0x00000004u, "DATA_TRUNCATION",             "Data truncation",       "The file or directory was truncated." },
    { 0x00000010u, "NAMED_DATA_OVERWRITE",        "Stream overwrite",      "Data in a named data stream was overwritten." },
    { 0x00000020u, "NAMED_DATA_EXTEND",           "Stream extend",         "A named data stream was extended." },
    { 0x00000040u, "NAMED_DATA_TRUNCATION",       "Stream truncation",     "A named data stream was truncated." },
    { 0x00000100u, "FILE_CREATE",                 "File create",           "A file or directory was created." },
    { 0x00000200u, "FILE_DELETE",                 "File delete",           "A file or directory was deleted." },
    { 0x00000400u, "EA_CHANGE",                   "EA change",             "The extended attributes changed." },
    { 0x00000800u, "SECURITY_CHANGE",             "Security change",       "The access rights (ACL) changed." },
    { 0x00001000u, "RENAME_OLD_NAME",             "Rename (old name)",     "The file was renamed; this record holds the old name." },
    { 0x00002000u, "RENAME_NEW_NAME",             "Rename (new name)",     "The file was renamed; this record holds the new name." },
    { 0x00004000u, "INDEXABLE_CHANGE",            "Indexable change",      "The content-indexing attribute changed." },
    { 0x00008000u, "BASIC_INFO_CHANGE",           "Basic info change",     "Attributes or timestamps changed." },
    { 0x00010000u, "HARD_LINK_CHANGE",            "Hard link change",      "A hard link was added or removed." },
    { 0x00020000u, "COMPRESSION_CHANGE",          "Compression change",    "The compression state changed." },
    { 0x00040000u, "ENCRYPTION_CHANGE",           "Encryption change",     "The encryption state changed." },
    { 0x00080000u, "OBJECT_ID_CHANGE",            "Object ID change",      "The object ID changed." },
    { 0x00100000u, "REPARSE_POINT_CHANGE",        "Reparse point change",  "The reparse point changed." },
    { 0x00200000u, "STREAM_CHANGE",               "Stream change",         "A named stream was added, removed or renamed." },
    { 0x00400000u, "TRANSACTED_CHANGE",           "Transacted change",     "The file was changed by a TxF transaction." },
    { 0x00800000u, "INTEGRITY_CHANGE",            "Integrity change",      "The integrity attribute changed." },
    { 0x01000000u, "DESIRED_STORAGE_CLASS_CHANGE","Storage class change",  "The desired storage class changed." },
    { 0x80000000u, "CLOSE",                       "Close",                 "The file or directory handle was closed." },
};
static const int kReasonN = (int)(sizeof(kReason) / sizeof(kReason[0]));

static const FlagDef kAttr[] =
{
    { 0x00000001u, "READONLY",              "ReadOnly",     "Read-only" },
    { 0x00000002u, "HIDDEN",                "Hidden",       "Hidden" },
    { 0x00000004u, "SYSTEM",                "System",       "System file" },
    { 0x00000010u, "DIRECTORY",             "Directory",    "Directory" },
    { 0x00000020u, "ARCHIVE",               "Archive",      "Archive bit set" },
    { 0x00000040u, "DEVICE",                "Device",       "Reserved for system use" },
    { 0x00000080u, "NORMAL",                "Normal",       "No other attributes set" },
    { 0x00000100u, "TEMPORARY",             "Temporary",    "Temporary file" },
    { 0x00000200u, "SPARSE_FILE",           "Sparse",       "Sparse file" },
    { 0x00000400u, "REPARSE_POINT",         "Reparse",      "Reparse point / symlink / junction" },
    { 0x00000800u, "COMPRESSED",            "Compressed",   "Compressed" },
    { 0x00001000u, "OFFLINE",               "Offline",      "Data not immediately available" },
    { 0x00002000u, "NOT_CONTENT_INDEXED",   "No index",     "Not indexed by the content indexer" },
    { 0x00004000u, "ENCRYPTED",             "Encrypted",    "Encrypted (EFS)" },
    { 0x00008000u, "INTEGRITY_STREAM",      "Integrity",    "Integrity stream" },
    { 0x00010000u, "VIRTUAL",               "Virtual",      "Reserved for system use" },
    { 0x00020000u, "NO_SCRUB_DATA",         "No scrub",     "Excluded from data integrity scan" },
    { 0x00040000u, "RECALL_ON_OPEN",        "Recall open",  "Recall on open" },
    { 0x00080000u, "PINNED",                "Pinned",       "Pinned (cloud)" },
    { 0x00100000u, "UNPINNED",              "Unpinned",     "Unpinned (cloud)" },
    { 0x00400000u, "RECALL_ON_DATA_ACCESS", "Recall data",  "Recall on data access" },
};
static const int kAttrN = (int)(sizeof(kAttr) / sizeof(kAttr[0]));

static const FlagDef kSource[] =
{
    { 0x1u, "DATA_MANAGEMENT",               "Data management",        "Operation by a data-management application (e.g. HSM)." },
    { 0x2u, "AUXILIARY_DATA",                "Auxiliary data",         "Operation on auxiliary data (does not change main data)." },
    { 0x4u, "REPLICATION_MANAGEMENT",        "Replication",            "Operation by the file replication service." },
    { 0x8u, "CLIENT_REPLICATION_MANAGEMENT", "Client replication",     "Operation by a client replication service." },
};
static const int kSourceN = (int)(sizeof(kSource) / sizeof(kSource[0]));

static std::string FlagNames(u32 v, const FlagDef* d, int n)
{
    std::string s;
    u32 known = 0;
    for (int i = 0; i < n; ++i)
        if (v & d[i].mask)
        {
            if (!s.empty()) s += "|";
            s += d[i].name;
            known |= d[i].mask;
        }
    u32 rest = v & ~known;
    if (rest)
    {
        char b[16];
        snprintf(b, sizeof(b), "0x%X", rest);
        if (!s.empty()) s += "|";
        s += b;
    }
    return s;
}

struct Rec
{
    u64 usn, ts, frn, parent;
    u32 reason, attrs, src, sec;
    u32 nameOff, dirIdx;
    uint16_t nameLen, recLen;
    uint8_t drive;
};

struct StreamApi
{
    bool ok = false;
    DWORD err = 0;
    u64 c = 0, a = 0, w = 0, ch = 0, size = 0, alloc = 0;
};

struct JrnlMeta
{
    bool ok = false;
    u64 recNo = 0;
    uint16_t seq = 0;
    u64 siC = 0, siM = 0, siMft = 0, siA = 0;
    bool hasFn = false;
    u64 fnC = 0, fnM = 0, fnMft = 0, fnA = 0;
    bool hasMax = false, maxResident = false;
    u64 maxSize = 0, maxDelta = 0, maxId = 0, maxLowest = 0, maxRealSize = 0;
    bool hasJ = false, jSparse = false;
    u64 jAlloc = 0, jReal = 0, jInit = 0;
    StreamApi apiMax, apiJ;
};

struct DriveInfo
{
    std::string volume, fsName, error;
    bool ok = false;
    u64 id = 0;
    long long firstUsn = 0, nextUsn = 0, lowestUsn = 0, maxUsn = 0;
    u64 maxSize = 0, allocDelta = 0;
    u64 oldestTs = 0, newestTs = 0, recCount = 0;
    double scanSeconds = 0;
    JrnlMeta meta;
};

struct Journal
{
    std::vector<Rec> recs;
    std::string names, namesLow;
    std::vector<std::string> dirs, dirsLow;
    std::vector<DriveInfo> drives;
    std::string error;
    u64 reasonCount[32];
    bool truncated = false;
    double scanSeconds = 0;
    Journal() { memset(reasonCount, 0, sizeof(reasonCount)); }

    std::string_view Name(const Rec& r) const { return std::string_view(names.data() + r.nameOff, r.nameLen); }
};

struct JD { u64 id; long long first, next, lowest, max; u64 maxSize, allocDelta; };
struct RD { long long start; DWORD mask; DWORD onlyClose; u64 timeout; u64 bytesToWait; u64 id; };
struct MED { u64 startFrn; long long low, high; };

struct DirInfo { u64 parent; std::string name; bool fromMft; };

struct ScanCtl
{
    std::atomic<bool> busy;
    std::atomic<int> phase;
    std::atomic<u64> recs, done, total, dirs;
    std::atomic<int> drive;
    std::atomic<int> driveNo, driveCount;
    Lock lk;
    std::shared_ptr<Journal> pending;
    ScanCtl() : busy(false), phase(0), recs(0), done(0), total(1), dirs(0), drive(0), driveNo(0), driveCount(0) {}
};
static ScanCtl g_scan;

static void AppendUtf8(std::string& out, const WCHAR* w, int n)
{
    bool ascii = true;
    for (int i = 0; i < n; ++i) if (w[i] >= 0x80) { ascii = false; break; }
    if (ascii) { for (int i = 0; i < n; ++i) out.push_back((char)w[i]); return; }
    int m = WideCharToMultiByte(CP_UTF8, 0, w, n, nullptr, 0, nullptr, nullptr);
    size_t old = out.size();
    out.resize(old + (size_t)m);
    WideCharToMultiByte(CP_UTF8, 0, w, n, &out[old], m, nullptr, nullptr);
}

static void PostJournal(std::shared_ptr<Journal> j)
{
    {
        Guard g(g_scan.lk);
        g_scan.pending = j;
    }
    g_scan.busy = false;
    g_scan.phase = 0;
}

static bool GetMftRecord(HANDLE hv, u64 recNo, std::vector<uint8_t>& rec, u64& gotFrn)
{
    NTFS_FILE_RECORD_INPUT_BUFFER in;
    in.FileReferenceNumber.QuadPart = (LONGLONG)recNo;
    std::vector<BYTE> out(sizeof(NTFS_FILE_RECORD_OUTPUT_BUFFER) + 8192);
    DWORD ret = 0;
    if (!DeviceIoControl(hv, FSCTL_GET_NTFS_FILE_RECORD, &in, sizeof(in), out.data(), (DWORD)out.size(), &ret, nullptr)) return false;
    NTFS_FILE_RECORD_OUTPUT_BUFFER* o = (NTFS_FILE_RECORD_OUTPUT_BUFFER*)out.data();
    gotFrn = (u64)o->FileReferenceNumber.QuadPart;
    if (o->FileRecordLength == 0 || o->FileRecordLength > 8192) return false;
    rec.assign(o->FileRecordBuffer, o->FileRecordBuffer + o->FileRecordLength);
    return true;
}

static void ApplyFixups(std::vector<uint8_t>& rec)
{
    if (rec.size() < 0x30) return;
    uint16_t uo = R16(&rec[4]), uc = R16(&rec[6]);
    if (uc < 2 || (size_t)uo + (size_t)uc * 2 > rec.size()) return;
    for (uint16_t i = 1; i < uc; ++i)
    {
        size_t pos = (size_t)i * 512 - 2;
        if (pos + 2 > rec.size()) break;
        rec[pos] = rec[uo + i * 2];
        rec[pos + 1] = rec[uo + i * 2 + 1];
    }
}

static bool ParseJrnlRecord(std::vector<uint8_t>& rec, JrnlMeta& m, bool onlyIdentify)
{
    if (rec.size() < 0x38 || memcmp(rec.data(), "FILE", 4) != 0) return false;
    ApplyFixups(rec);
    uint16_t flags = R16(&rec[0x16]);
    if (!(flags & 1)) return false;
    uint16_t ao = R16(&rec[0x14]);
    u32 used = R32(&rec[0x18]);
    if (used > rec.size()) used = (u32)rec.size();
    m.seq = R16(&rec[0x10]);

    bool nameMatch = false;
    JrnlMeta tmp = m;
    size_t p = ao;
    while (p + 16 <= used)
    {
        u32 type = R32(&rec[p]);
        if (type == 0xFFFFFFFFu) break;
        u32 len = R32(&rec[p + 4]);
        if (len < 16 || p + len > used) break;
        uint8_t nonres = rec[p + 8], nlen = rec[p + 9];
        uint16_t noff = R16(&rec[p + 10]), aflags = R16(&rec[p + 12]);
        std::wstring an;
        if (nlen && (size_t)noff + (size_t)nlen * 2 <= len)
        {
            an.resize(nlen);
            memcpy(&an[0], &rec[p + noff], (size_t)nlen * 2);
        }
        if (!nonres)
        {
            u32 vlen = R32(&rec[p + 0x10]);
            uint16_t voff = R16(&rec[p + 0x14]);
            if ((size_t)voff + vlen <= len)
            {
                const uint8_t* v = &rec[p + voff];
                if (type == 0x10 && an.empty() && vlen >= 32)
                {
                    tmp.siC = R64(v); tmp.siM = R64(v + 8); tmp.siMft = R64(v + 16); tmp.siA = R64(v + 24);
                }
                else if (type == 0x30 && vlen >= 0x42)
                {
                    uint8_t fnl = v[0x40];
                    if (0x42u + (u32)fnl * 2 <= vlen)
                    {
                        std::wstring fn(fnl, L'\0');
                        memcpy(&fn[0], v + 0x42, (size_t)fnl * 2);
                        u64 parent = R64(v) & 0xFFFFFFFFFFFFULL;
                        if (fn == L"$UsnJrnl" && parent == 11) nameMatch = true;
                        if (!tmp.hasFn)
                        {
                            tmp.hasFn = true;
                            tmp.fnC = R64(v + 8); tmp.fnM = R64(v + 0x10); tmp.fnMft = R64(v + 0x18); tmp.fnA = R64(v + 0x20);
                        }
                    }
                }
                else if (type == 0x80 && an == L"$Max" && vlen >= 32)
                {
                    tmp.hasMax = true; tmp.maxResident = true;
                    tmp.maxSize = R64(v); tmp.maxDelta = R64(v + 8); tmp.maxId = R64(v + 16); tmp.maxLowest = R64(v + 24);
                    tmp.maxRealSize = vlen;
                }
                else if (type == 0x80 && an == L"$J")
                {
                    tmp.hasJ = true; tmp.jReal = vlen;
                }
            }
        }
        else if (len >= 0x40 && type == 0x80)
        {
            u64 alloc = R64(&rec[p + 0x28]), real = R64(&rec[p + 0x30]), init = R64(&rec[p + 0x38]);
            if (an == L"$J")
            {
                tmp.hasJ = true; tmp.jAlloc = alloc; tmp.jReal = real; tmp.jInit = init; tmp.jSparse = (aflags & 0x8000) != 0;
            }
            else if (an == L"$Max")
            {
                tmp.hasMax = true; tmp.maxRealSize = real;
            }
        }
        p += len;
    }
    if (onlyIdentify && !nameMatch) return false;
    m = tmp;
    m.ok = true;
    return true;
}

static void QueryStreamApi(const std::wstring& path, StreamApi& s)
{
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) { s.err = GetLastError(); return; }
    FILE_BASIC_INFO bi;
    if (GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof(bi)))
    {
        s.c = (u64)bi.CreationTime.QuadPart;
        s.a = (u64)bi.LastAccessTime.QuadPart;
        s.w = (u64)bi.LastWriteTime.QuadPart;
        s.ch = (u64)bi.ChangeTime.QuadPart;
        s.ok = true;
    }
    FILE_STANDARD_INFO si;
    if (GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof(si)))
    {
        s.size = (u64)si.EndOfFile.QuadPart;
        s.alloc = (u64)si.AllocationSize.QuadPart;
    }
    CloseHandle(h);
}

static std::vector<std::wstring> EnumDrives()
{
    std::vector<std::wstring> v;
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i)
    {
        if (!(mask & (1u << i))) continue;
        wchar_t root[4] = { (wchar_t)(L'A' + i), L':', L'\\', 0 };
        UINT t = GetDriveTypeW(root);
        if (t == DRIVE_FIXED || t == DRIVE_REMOVABLE) v.push_back(std::wstring(root, 2));
    }
    return v;
}

static void ScanVolume(Journal& J, int di, const std::wstring& vol, size_t kMaxRecs)
{
    DriveInfo& D = J.drives[di];
    DWORD t0 = GetTickCount();
    g_scan.drive = (int)vol[0];
    g_scan.phase = 1;
    g_scan.done = 0; g_scan.total = 1; g_scan.dirs = 0;

    std::wstring vp = L"\\\\.\\" + vol;
    HANDLE hv = CreateFileW(vp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (hv == INVALID_HANDLE_VALUE)
    {
        D.error = "Could not open volume (error " + std::to_string(GetLastError()) + "). Run as Administrator.";
        return;
    }

    JD jd;
    memset(&jd, 0, sizeof(jd));
    DWORD ret = 0;
    if (!DeviceIoControl(hv, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &ret, nullptr))
    {
        D.error = "No active USN journal (error " + std::to_string(GetLastError()) + ").";
        CloseHandle(hv);
        return;
    }
    D.id = jd.id; D.firstUsn = jd.first; D.nextUsn = jd.next; D.lowestUsn = jd.lowest; D.maxUsn = jd.max;
    D.maxSize = jd.maxSize; D.allocDelta = jd.allocDelta;

    g_scan.phase = 2;
    std::unordered_map<u64, DirInfo> dirMap;
    dirMap.reserve(1 << 17);
    {
        MED med;
        med.startFrn = 0; med.low = 0; med.high = jd.next;
        std::vector<BYTE> buf(1 << 20);
        for (;;)
        {
            ret = 0;
            if (!DeviceIoControl(hv, FSCTL_ENUM_USN_DATA, &med, sizeof(med), buf.data(), (DWORD)buf.size(), &ret, nullptr)) break;
            if (ret <= sizeof(u64)) break;
            u64 next = R64(buf.data());
            size_t off = 8;
            while (off + 60 <= ret)
            {
                const uint8_t* p = &buf[off];
                u32 len = R32(p);
                if (len < 60 || off + len > ret) break;
                if (R16(p + 4) == 2 && (R32(p + 52) & 0x10))
                {
                    uint16_t nl = R16(p + 56), no = R16(p + 58);
                    if ((size_t)no + nl <= len)
                    {
                        DirInfo d;
                        d.parent = R64(p + 16);
                        d.fromMft = true;
                        AppendUtf8(d.name, (const WCHAR*)(p + no), nl / 2);
                        dirMap[R64(p + 8)] = d;
                    }
                }
                off += len;
            }
            med.startFrn = next;
            g_scan.dirs = dirMap.size();
        }
    }

    g_scan.phase = 3;
    const size_t startRecs = J.recs.size();
    {
        long long range = jd.next - jd.first;
        if (range <= 0) range = 1;
        g_scan.total = (u64)range;
        size_t room = kMaxRecs > J.recs.size() ? kMaxRecs - J.recs.size() : 0;
        size_t est = (size_t)std::min<long long>((range / 90) + 4096, (long long)room);
        J.recs.reserve(J.recs.size() + est);
        J.names.reserve(J.names.size() + est * 24);
        J.namesLow.reserve(J.namesLow.size() + est * 24);
    }

    std::vector<BYTE> buf(4 << 20);
    RD rd;
    memset(&rd, 0, sizeof(rd));
    rd.start = jd.first;
    rd.mask = 0xFFFFFFFFu;
    rd.id = jd.id;

    int retries = 0;
    for (;;)
    {
        ret = 0;
        if (!DeviceIoControl(hv, FSCTL_READ_USN_JOURNAL, &rd, sizeof(rd), buf.data(), (DWORD)buf.size(), &ret, nullptr))
        {
            DWORD e = GetLastError();
            if (e == ERROR_JOURNAL_ENTRY_DELETED && retries++ < 3)
            {
                JD nj;
                memset(&nj, 0, sizeof(nj));
                if (DeviceIoControl(hv, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &nj, sizeof(nj), &ret, nullptr)) { rd.start = nj.first; continue; }
            }
            break;
        }
        if (ret <= sizeof(u64)) break;
        long long next = (long long)R64(buf.data());
        size_t off = 8;
        while (off + 60 <= ret)
        {
            const uint8_t* p = &buf[off];
            u32 len = R32(p);
            if (len < 60 || off + len > ret) break;
            if (R16(p + 4) == 2)
            {
                if (J.recs.size() >= kMaxRecs) J.truncated = true;
                else
                {
                    uint16_t nl = R16(p + 56), no = R16(p + 58);
                    if ((size_t)no + nl <= len)
                    {
                        Rec r;
                        r.frn = R64(p + 8);
                        r.parent = R64(p + 16);
                        r.usn = R64(p + 24);
                        r.ts = R64(p + 32);
                        r.reason = R32(p + 40);
                        r.src = R32(p + 44);
                        r.sec = R32(p + 48);
                        r.attrs = R32(p + 52);
                        r.recLen = (uint16_t)std::min<u32>(len, 65535);
                        r.dirIdx = 0;
                        r.drive = (uint8_t)di;
                        r.nameOff = (u32)J.names.size();
                        AppendUtf8(J.names, (const WCHAR*)(p + no), nl / 2);
                        size_t nlen8 = J.names.size() - r.nameOff;
                        r.nameLen = (uint16_t)std::min<size_t>(nlen8, 65535);
                        size_t lo = J.namesLow.size();
                        J.namesLow.append(J.names, r.nameOff, nlen8);
                        for (size_t k = lo; k < J.namesLow.size(); ++k)
                            if (J.namesLow[k] >= 'A' && J.namesLow[k] <= 'Z') J.namesLow[k] = (char)(J.namesLow[k] + 32);

                        if (PlausibleFt(r.ts))
                        {
                            if (D.oldestTs == 0 || r.ts < D.oldestTs) D.oldestTs = r.ts;
                            if (r.ts > D.newestTs) D.newestTs = r.ts;
                        }
                        for (int b = 0; b < 32; ++b) if (r.reason & (1u << b)) J.reasonCount[b]++;

                        if (r.attrs & 0x10)
                        {
                            std::unordered_map<u64, DirInfo>::iterator it = dirMap.find(r.frn);
                            if (it == dirMap.end() || !it->second.fromMft)
                            {
                                DirInfo d;
                                d.parent = r.parent;
                                d.fromMft = false;
                                d.name.assign(J.names, r.nameOff, nlen8);
                                dirMap[r.frn] = d;
                            }
                        }
                        J.recs.push_back(r);
                    }
                }
            }
            off += len;
        }
        g_scan.recs = J.recs.size();
        if (next <= rd.start) break;
        rd.start = next;
        long long done = rd.start - jd.first;
        g_scan.done = done > 0 ? (u64)done : 0;
        if (rd.start >= jd.next) break;
        if (J.truncated) break;
    }
    g_scan.done = g_scan.total.load();

    g_scan.phase = 4;
    {
        std::unordered_map<u64, u32> memo;
        memo.reserve(1 << 15);
        const std::string& volStr = D.volume;
        for (size_t i = startRecs; i < J.recs.size(); ++i)
        {
            Rec& r = J.recs[i];
            std::unordered_map<u64, u32>::iterator mi = memo.find(r.parent);
            if (mi != memo.end()) { r.dirIdx = mi->second; continue; }

            std::vector<const std::string*> parts;
            u64 cur = r.parent;
            bool rooted = false;
            for (int depth = 0; depth < 160; ++depth)
            {
                if ((cur & 0xFFFFFFFFFFFFULL) == 5) { rooted = true; break; }
                std::unordered_map<u64, DirInfo>::iterator it = dirMap.find(cur);
                if (it == dirMap.end()) break;
                parts.push_back(&it->second.name);
                if (it->second.parent == cur) break;
                cur = it->second.parent;
            }
            std::string path = rooted ? volStr : (volStr + "\\<unresolved:" + Hex64(cur) + ">");
            if (parts.empty() && rooted) path += "\\";
            for (size_t k = parts.size(); k-- > 0;) { path += "\\"; path += *parts[k]; }
            u32 idx = (u32)J.dirs.size();
            J.dirs.push_back(path);
            memo[r.parent] = idx;
            r.dirIdx = idx;
        }
    }

    g_scan.phase = 5;
    {
        std::vector<uint8_t> rec;
        u64 got = 0;
        for (u64 rn = 24; rn < 6000; ++rn)
        {
            if (!GetMftRecord(hv, rn, rec, got)) continue;
            if ((got & 0xFFFFFFFFFFFFULL) != rn) continue;
            JrnlMeta m;
            if (ParseJrnlRecord(rec, m, true))
            {
                m.recNo = rn;
                D.meta = m;
                break;
            }
        }
        std::wstring base = vol + L"\\$Extend\\$UsnJrnl";
        QueryStreamApi(base + L":$Max", D.meta.apiMax);
        QueryStreamApi(base + L":$J", D.meta.apiJ);
    }
    CloseHandle(hv);

    D.recCount = J.recs.size() - startRecs;
    D.ok = true;
    D.scanSeconds = (GetTickCount() - t0) / 1000.0;
}

static void ScanWorker()
{
    DWORD t0 = GetTickCount();
    std::shared_ptr<Journal> J = std::make_shared<Journal>();
    J->dirs.push_back("<unresolved>");
    g_scan.recs = 0;
    g_scan.drive = 0;
    g_scan.driveNo = 0;

    std::vector<std::wstring> vols = EnumDrives();
    std::vector<int> todo;
    for (size_t i = 0; i < vols.size() && J->drives.size() < 26; ++i)
    {
        wchar_t fs[64] = { 0 };
        std::wstring root = vols[i] + L"\\";
        if (!GetVolumeInformationW(root.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fs, 64)) continue;
        DriveInfo d;
        d.volume = Narrow(vols[i]);
        d.fsName = Narrow(fs);
        if (wcscmp(fs, L"NTFS") != 0) d.error = "Not NTFS (" + d.fsName + ")";
        else todo.push_back((int)J->drives.size());
        J->drives.push_back(d);
    }
    g_scan.driveCount = (int)todo.size();

    const size_t kMaxRecs = 6000000;
    for (size_t k = 0; k < todo.size(); ++k)
    {
        g_scan.driveNo = (int)k + 1;
        int di = todo[k];
        ScanVolume(*J, di, Widen(J->drives[(size_t)di].volume), kMaxRecs);
        if (J->truncated) break;
    }

    J->dirsLow.reserve(J->dirs.size());
    for (size_t i = 0; i < J->dirs.size(); ++i) J->dirsLow.push_back(Lower(J->dirs[i]));

    bool any = false;
    for (size_t i = 0; i < J->drives.size(); ++i) if (J->drives[i].ok) any = true;
    if (!any)
        J->error = "No NTFS drive with a readable USN journal was found. Run as Administrator.";
    J->scanSeconds = (GetTickCount() - t0) / 1000.0;
    PostJournal(J);
}

static void StartScan()
{
    if (g_scan.busy.exchange(true)) return;
    RunAsync([]() { ScanWorker(); });
}

struct Filter
{
    std::vector<std::string> nameInc, nameExc, dirInc, dirExc, extInc, extExc;
    u32 rInc = 0, rExc = 0, aInc = 0, aExc = 0, sInc = 0, sExc = 0;
    bool rAll = false, hideCloseOnly = false;
    int kind = 0;
    u64 tMin = 0, tMax = ~0ULL, usnMin = 0, usnMax = ~0ULL;
    bool hasFrn = false;
    u64 frn = 0;
    u32 driveMask = 0xFFFFFFFFu;
    int sortCol = 0;
    bool asc = false;
};

static std::shared_ptr<Journal> g_j;
static std::vector<uint32_t> g_view;

static std::atomic<int> g_fGen(0);
static std::atomic<bool> g_fBusy(false);
static Lock g_fLock;
static std::vector<uint32_t>* g_fPending = nullptr;

static bool ContainsAll(std::string_view hay, const std::vector<std::string>& inc, const std::vector<std::string>& exc)
{
    for (size_t i = 0; i < inc.size(); ++i) if (hay.find(inc[i]) == std::string_view::npos) return false;
    for (size_t i = 0; i < exc.size(); ++i) if (hay.find(exc[i]) != std::string_view::npos) return false;
    return true;
}

static void FilterWorker(std::shared_ptr<Journal> jp, Filter f, int gen)
{
    const Journal& J = *jp;
    size_t n = J.recs.size();

    std::vector<char> dirOk(J.dirs.size(), 1);
    if (!f.dirInc.empty() || !f.dirExc.empty())
        for (size_t i = 0; i < J.dirsLow.size(); ++i) dirOk[i] = ContainsAll(J.dirsLow[i], f.dirInc, f.dirExc) ? 1 : 0;
    bool nameFilter = !f.nameInc.empty() || !f.nameExc.empty();
    bool extFilter = !f.extInc.empty() || !f.extExc.empty();

    std::vector<uint32_t>* out = new std::vector<uint32_t>();
    out->reserve(n / 2 + 16);
    for (size_t i = 0; i < n; ++i)
    {
        if ((i & 0xFFFF) == 0 && g_fGen.load() != gen) { delete out; return; }
        const Rec& r = J.recs[i];
        if (!((f.driveMask >> r.drive) & 1u)) continue;
        if (r.usn < f.usnMin || r.usn > f.usnMax) continue;
        if (r.ts < f.tMin || r.ts > f.tMax) continue;
        if (f.rInc)
        {
            if (f.rAll ? ((r.reason & f.rInc) != f.rInc) : ((r.reason & f.rInc) == 0)) continue;
        }
        if (r.reason & f.rExc) continue;
        if (f.hideCloseOnly && r.reason == 0x80000000u) continue;
        bool isDir = (r.attrs & 0x10) != 0;
        if (f.kind == 1 && isDir) continue;
        if (f.kind == 2 && !isDir) continue;
        if (f.aInc && (r.attrs & f.aInc) != f.aInc) continue;
        if (r.attrs & f.aExc) continue;
        if (f.sInc && (r.src & f.sInc) == 0) continue;
        if (r.src & f.sExc) continue;
        if (f.hasFrn)
        {
            if ((f.frn >> 48) == 0) { if ((r.frn & 0xFFFFFFFFFFFFULL) != f.frn) continue; }
            else if (r.frn != f.frn) continue;
        }
        if (!dirOk[r.dirIdx]) continue;
        if (nameFilter && !ContainsAll(std::string_view(J.namesLow.data() + r.nameOff, r.nameLen), f.nameInc, f.nameExc)) continue;
        if (extFilter)
        {
            std::string_view nm(J.namesLow.data() + r.nameOff, r.nameLen);
            size_t dot = nm.rfind('.');
            std::string_view ext = dot == std::string_view::npos ? std::string_view() : nm.substr(dot + 1);
            bool inc = f.extInc.empty();
            for (size_t e = 0; e < f.extInc.size(); ++e) if (ext == f.extInc[e]) { inc = true; break; }
            if (!inc) continue;
            bool exc = false;
            for (size_t e = 0; e < f.extExc.size(); ++e) if (ext == f.extExc[e]) { exc = true; break; }
            if (exc) continue;
        }
        out->push_back((uint32_t)i);
    }

    int sc = f.sortCol;
    bool asc = f.asc;
    if (sc == 0 && J.drives.size() <= 1)
    {
        if (!asc) std::reverse(out->begin(), out->end());
    }
    else
    {
        std::vector<uint32_t> rank;
        if (sc == 4 || sc == 10)
        {
            std::vector<uint32_t> order(J.dirsLow.size());
            for (size_t i = 0; i < order.size(); ++i) order[i] = (uint32_t)i;
            std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return J.dirsLow[a] < J.dirsLow[b]; });
            rank.resize(order.size());
            for (size_t i = 0; i < order.size(); ++i) rank[order[i]] = (uint32_t)i;
        }
        const std::vector<Rec>& R = J.recs;
        std::sort(out->begin(), out->end(), [&](uint32_t a, uint32_t b)
        {
            const Rec& x = R[a];
            const Rec& y = R[b];
            int c = 0;
            switch (sc)
            {
            case 0: c = x.usn < y.usn ? -1 : (x.usn > y.usn ? 1 : 0); break;
            case 1: c = x.ts < y.ts ? -1 : (x.ts > y.ts ? 1 : 0); break;
            case 2: c = x.reason < y.reason ? -1 : (x.reason > y.reason ? 1 : 0); break;
            case 3:
            {
                std::string_view nx(J.namesLow.data() + x.nameOff, x.nameLen), ny(J.namesLow.data() + y.nameOff, y.nameLen);
                c = nx.compare(ny);
                break;
            }
            case 4: c = rank[x.dirIdx] < rank[y.dirIdx] ? -1 : (rank[x.dirIdx] > rank[y.dirIdx] ? 1 : 0); break;
            case 10:
            {
                uint32_t rx = rank[x.dirIdx], ry = rank[y.dirIdx];
                if (rx != ry) { c = rx < ry ? -1 : 1; break; }
                std::string_view nx(J.namesLow.data() + x.nameOff, x.nameLen), ny(J.namesLow.data() + y.nameOff, y.nameLen);
                c = nx.compare(ny);
                break;
            }
            case 5: c = x.attrs < y.attrs ? -1 : (x.attrs > y.attrs ? 1 : 0); break;
            case 6: c = x.frn < y.frn ? -1 : (x.frn > y.frn ? 1 : 0); break;
            case 7: c = x.parent < y.parent ? -1 : (x.parent > y.parent ? 1 : 0); break;
            case 8: c = x.src < y.src ? -1 : (x.src > y.src ? 1 : 0); break;
            default: c = x.sec < y.sec ? -1 : (x.sec > y.sec ? 1 : 0); break;
            }
            if (c == 0) return asc ? a < b : a > b;
            return asc ? c < 0 : c > 0;
        });
    }

    if (g_fGen.load() != gen) { delete out; return; }
    {
        Guard g(g_fLock);
        delete g_fPending;
        g_fPending = out;
    }
    g_fBusy = false;
}

static void StartFilter(const Filter& f)
{
    if (!g_j) return;
    int gen = ++g_fGen;
    g_fBusy = true;
    std::shared_ptr<Journal> jp = g_j;
    RunAsync([jp, f, gen]() { FilterWorker(jp, f, gen); });
}

static float g_scale = 1.0f;
static ImFont* g_fontBig = nullptr;
static ImFont* g_fontSemi = nullptr;
static ImFont* g_fontMono = nullptr;
static bool g_hasIcons = false;

#define IC_REFRESH  "\xEE\x9C\xAC"
#define IC_SETTINGS "\xEE\x9C\x93"
#define IC_SAVE     "\xEE\x9D\x8E"
#define IC_FOLDER   "\xEE\xA0\xB8"
#define IC_HISTORY  "\xEE\xA0\x9C"
#define IC_COPY     "\xEE\xA3\x88"
#define IC_SEARCH   "\xEE\x9C\xA1"

static std::string Ico(const char* icon, const char* label)
{
    return g_hasIcons ? (std::string(icon) + "  " + label) : std::string(label);
}

static ImVec4 Col(int r, int g, int b, int a = 255) { return ImVec4(r / 255.f, g / 255.f, b / 255.f, a / 255.f); }
static ImU32 U32(const ImVec4& c) { return ImGui::ColorConvertFloat4ToU32(c); }
static ImVec4 WithA(const ImVec4& c, float a) { return ImVec4(c.x, c.y, c.z, a); }
static ImVec4 Lighten(const ImVec4& c, float t) { return ImVec4(c.x + (1 - c.x) * t, c.y + (1 - c.y) * t, c.z + (1 - c.z) * t, c.w); }
static ImVec4 Darken(const ImVec4& c, float t) { return ImVec4(c.x * (1 - t), c.y * (1 - t), c.z * (1 - t), c.w); }

static const ImVec4 kPresets[6] =
{
    Col(76, 141, 255), Col(139, 92, 246), Col(45, 212, 191), Col(244, 114, 182), Col(251, 191, 36), Col(74, 222, 128)
};
static ImVec4 Accent()
{
    if (g_set.accentIdx >= 0 && g_set.accentIdx < 6) return kPresets[g_set.accentIdx];
    unsigned c = g_set.customRgb;
    return ImVec4(((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f, 1.f);
}
static const ImVec4 kMuted = Col(139, 146, 163);
static const ImVec4 kGreen = Col(74, 222, 128);
static const ImVec4 kRed = Col(248, 113, 113);
static const ImVec4 kAmber = Col(251, 191, 36);
static const ImVec4 kBlue = Col(96, 165, 250);
static const ImVec4 kViolet = Col(167, 139, 250);
static const ImVec4 kTeal = Col(45, 212, 191);
static const ImVec4 kGray = Col(148, 155, 170);

static ImVec4 ReasonColor(u32 m)
{
    if (m == 0x100u) return kGreen;
    if (m == 0x200u) return kRed;
    if (m == 0x1000u || m == 0x2000u) return kAmber;
    if (m == 0x80000000u) return kGray;
    if (m <= 0x40u) return kBlue;
    if (m == 0x800u || m == 0x8000u || m == 0x400u) return kViolet;
    return kTeal;
}

static void ApplyTheme()
{
    float ui = g_set.uiScalePct / 100.f;
    float sc = g_scale * ui;
    ImGuiStyle& s = ImGui::GetStyle();
    s = ImGuiStyle();
    float padY = g_set.density == 0 ? 3.f : (g_set.density == 1 ? 6.f : 10.f);
    s.WindowRounding = 10.0f;
    s.ChildRounding = 12.0f;
    s.FrameRounding = 8.0f;
    s.PopupRounding = 10.0f;
    s.ScrollbarRounding = 10.0f;
    s.GrabRounding = 8.0f;
    s.WindowBorderSize = 0.0f;
    s.FrameBorderSize = 0.0f;
    s.PopupBorderSize = 1.0f;
    s.WindowPadding = ImVec2(26, 20);
    s.FramePadding = ImVec2(12, 7);
    s.ItemSpacing = ImVec2(10, 10);
    s.ItemInnerSpacing = ImVec2(8, 6);
    s.CellPadding = ImVec2(10, padY);
    s.ScrollbarSize = 11.0f;
    s.SeparatorTextBorderSize = 1.0f;
    s.SeparatorTextPadding = ImVec2(18, 3);
    s.ScaleAllSizes(sc);

    ImVec4 acc = Accent();
    ImVec4* c = s.Colors;
    c[ImGuiCol_Text]                 = Col(233, 236, 243);
    c[ImGuiCol_TextDisabled]         = kMuted;
    c[ImGuiCol_WindowBg]             = Col(17, 19, 25);
    c[ImGuiCol_ChildBg]              = Col(26, 29, 37, 235);
    c[ImGuiCol_PopupBg]              = Col(24, 27, 35);
    c[ImGuiCol_Border]               = Col(255, 255, 255, 22);
    c[ImGuiCol_FrameBg]              = Col(33, 37, 47);
    c[ImGuiCol_FrameBgHovered]       = Col(40, 45, 57);
    c[ImGuiCol_FrameBgActive]        = Col(47, 52, 66);
    c[ImGuiCol_CheckMark]            = acc;
    c[ImGuiCol_SliderGrab]           = acc;
    c[ImGuiCol_SliderGrabActive]     = Lighten(acc, 0.2f);
    c[ImGuiCol_Button]               = Col(40, 45, 57);
    c[ImGuiCol_ButtonHovered]        = Col(54, 60, 76);
    c[ImGuiCol_ButtonActive]         = Col(46, 51, 64);
    c[ImGuiCol_Header]               = WithA(acc, 0.22f);
    c[ImGuiCol_HeaderHovered]        = WithA(acc, 0.14f);
    c[ImGuiCol_HeaderActive]         = WithA(acc, 0.30f);
    c[ImGuiCol_ScrollbarBg]          = Col(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab]        = Col(62, 68, 84);
    c[ImGuiCol_ScrollbarGrabHovered] = Col(82, 90, 110);
    c[ImGuiCol_ScrollbarGrabActive]  = Col(102, 112, 136);
    c[ImGuiCol_Separator]            = Col(255, 255, 255, 22);
    c[ImGuiCol_TableHeaderBg]        = Col(22, 25, 32);
    c[ImGuiCol_TableBorderStrong]    = Col(255, 255, 255, 28);
    c[ImGuiCol_TableBorderLight]     = Col(255, 255, 255, 28);
    c[ImGuiCol_TableRowBg]           = Col(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt]        = g_set.zebra ? Col(255, 255, 255, 6) : Col(0, 0, 0, 0);
    c[ImGuiCol_TextSelectedBg]       = WithA(acc, 0.35f);
    c[ImGuiCol_NavHighlight]         = Col(0, 0, 0, 0);
    c[ImGuiCol_PlotHistogram]        = acc;
    c[ImGuiCol_ModalWindowDimBg]     = Col(5, 6, 10, 150);
    c[ImGuiCol_TitleBg]              = Col(24, 27, 35);
    c[ImGuiCol_TitleBgActive]        = Col(24, 27, 35);
    c[ImGuiCol_ResizeGrip]           = Col(0, 0, 0, 0);
    ImGui::GetIO().FontGlobalScale = ui;
}

static bool AccentButton(const char* label, const ImVec2& size = ImVec2(0, 0))
{
    ImVec4 acc = Accent();
    ImGui::PushStyleColor(ImGuiCol_Button, acc);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Lighten(acc, 0.18f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, Darken(acc, 0.15f));
    ImGui::PushStyleColor(ImGuiCol_Text, Col(255, 255, 255));
    bool r = ImGui::Button(label, size);
    ImGui::PopStyleColor(4);
    return r;
}
static float BtnW(const std::string& label)
{
    return ImGui::CalcTextSize(label.c_str()).x + ImGui::GetStyle().FramePadding.x * 2;
}

static void Chip(const char* text, const ImVec4& col)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float em = ImGui::GetFontSize();
    ImVec2 ts = ImGui::CalcTextSize(text);
    ImVec2 pad(em * 0.55f, em * 0.08f);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 sz(ts.x + pad.x * 2, ts.y + pad.y * 2);
    dl->AddRectFilled(p, p + sz, U32(WithA(col, 0.16f)), sz.y * 0.5f);
    dl->AddText(ImVec2(p.x + pad.x, p.y + pad.y), U32(col), text);
    ImGui::Dummy(sz);
}

static void CardBegin(const char* id, const ImVec2& size, bool scroll = false)
{
    float em = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, em * 0.85f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em * 1.1f, em * 0.85f));
    ImGui::BeginChild(id, size, ImGuiChildFlags_Borders,
                      scroll ? 0 : (ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse));
}
static void CardEnd()
{
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
}

static void StatCard(const char* id, const char* label, const std::string& value, const std::string& sub, float w, const ImVec4& tint)
{
    float em = ImGui::GetFontSize();
    CardBegin(id, ImVec2(w, em * 4.9f));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 wp = ImGui::GetWindowPos();
    ImVec2 ws = ImGui::GetWindowSize();
    dl->AddRectFilled(ImVec2(wp.x + em * 0.45f, wp.y + em * 0.9f), ImVec2(wp.x + em * 0.45f + em * 0.22f, wp.y + ws.y - em * 0.9f),
                      U32(tint), em * 0.11f);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + em * 0.5f);
    ImGui::BeginGroup();
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::TextUnformatted(label);
    ImGui::PopStyleColor();
    ImGui::PushFont(g_fontSemi);
    ImGui::TextUnformatted(value.c_str());
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, Col(110, 117, 135));
    ImGui::TextUnformatted(sub.c_str());
    ImGui::PopStyleColor();
    ImGui::EndGroup();
    CardEnd();
}

static int PillTabs(const char* id, const std::vector<std::string>& labels, int cur)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float em = ImGui::GetFontSize();
    float padX = em * 1.0f, padY = em * 0.45f, rounding = em * 0.9f;
    ImVec4 acc = Accent();
    int result = cur;
    ImGui::PushID(id);
    for (size_t i = 0; i < labels.size(); ++i)
    {
        if (i) ImGui::SameLine(0, em * 0.45f);
        ImVec2 ts = ImGui::CalcTextSize(labels[i].c_str());
        ImVec2 sz(ts.x + padX * 2, ts.y + padY * 2);
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::PushID((int)i);
        bool clicked = ImGui::InvisibleButton("##tab", sz);
        bool hov = ImGui::IsItemHovered();
        ImGui::PopID();
        bool active = (int)i == cur;
        if (active)
        {
            dl->AddRectFilled(p, p + sz, U32(WithA(acc, 0.20f)), rounding);
            dl->AddRect(p, p + sz, U32(WithA(acc, 0.55f)), rounding, 0, 1.0f);
        }
        else if (hov)
            dl->AddRectFilled(p, p + sz, U32(Col(255, 255, 255, 14)), rounding);
        dl->AddText(ImVec2(p.x + padX, p.y + padY), U32(active ? Lighten(acc, 0.35f) : (hov ? Col(220, 224, 235) : kMuted)), labels[i].c_str());
        if (clicked) result = (int)i;
    }
    ImGui::PopID();
    return result;
}

static bool g_flowFirst = true;
static void FlowStart() { g_flowFirst = true; }
static void FlowPlace(float w)
{
    float sp = ImGui::GetStyle().ItemSpacing.x * 0.7f;
    if (!g_flowFirst)
    {
        float x = ImGui::GetItemRectMax().x + sp;
        float right = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - ImGui::GetStyle().ScrollbarSize;
        if (x + w <= right) ImGui::SameLine(0, sp);
    }
    g_flowFirst = false;
}

static bool TriChip(const char* id, const char* label, u32 mask, u32& inc, u32& exc, const ImVec4& col, const std::string& tip)
{
    int st = (inc & mask) ? 1 : ((exc & mask) ? 2 : 0);
    float em = ImGui::GetFontSize();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 ts = ImGui::CalcTextSize(label);
    ImVec2 pad(em * 0.6f, em * 0.2f);
    ImVec2 sz(ts.x + pad.x * 2, ts.y + pad.y * 2);
    FlowPlace(sz.x);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushID(id);
    bool clicked = ImGui::InvisibleButton("##tri", sz);
    bool hov = ImGui::IsItemHovered();
    bool rclick = hov && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    ImGui::PopID();
    bool changed = false;
    if (clicked)
    {
        st = (st + 1) % 3;
        changed = true;
    }
    if (rclick) { st = 0; changed = true; }
    if (changed)
    {
        inc &= ~mask; exc &= ~mask;
        if (st == 1) inc |= mask;
        else if (st == 2) exc |= mask;
    }
    float r = sz.y * 0.5f;
    if (st == 0)
    {
        dl->AddRectFilled(p, p + sz, hov ? U32(Col(255, 255, 255, 14)) : 0, r);
        dl->AddRect(p, p + sz, U32(Col(255, 255, 255, 40)), r, 0, 1.0f);
        dl->AddText(ImVec2(p.x + pad.x, p.y + pad.y), U32(hov ? Col(220, 224, 235) : kMuted), label);
    }
    else if (st == 1)
    {
        dl->AddRectFilled(p, p + sz, U32(WithA(col, 0.26f)), r);
        dl->AddRect(p, p + sz, U32(WithA(col, 0.9f)), r, 0, 1.0f);
        dl->AddText(ImVec2(p.x + pad.x, p.y + pad.y), U32(Lighten(col, 0.25f)), label);
    }
    else
    {
        dl->AddRectFilled(p, p + sz, U32(WithA(kRed, 0.22f)), r);
        dl->AddRect(p, p + sz, U32(WithA(kRed, 0.9f)), r, 0, 1.0f);
        dl->AddText(ImVec2(p.x + pad.x, p.y + pad.y), U32(kRed), label);
        dl->AddLine(ImVec2(p.x + pad.x * 0.6f, p.y + sz.y * 0.5f), ImVec2(p.x + sz.x - pad.x * 0.6f, p.y + sz.y * 0.5f), U32(WithA(kRed, 0.8f)), 1.0f);
    }
    if (hov && !tip.empty())
        ImGui::SetTooltip("%s\n\nClick: include   Click again: exclude   Right-click: clear", tip.c_str());
    return changed;
}

static char g_qName[256] = "", g_qDir[256] = "", g_qExt[128] = "";
static char g_qFrom[48] = "", g_qTo[48] = "";
static int g_timePreset = 0;
static u32 g_rInc = 0, g_rExc = 0, g_aInc = 0, g_aExc = 0;
static bool g_rAll = false;
static int g_kind = 0;
static bool g_driveShow[26];
static bool g_filterDirty = true;
static double g_filterStamp = 0;
static int g_sortCol = 1;
static bool g_sortAsc = false;
static int g_sel = -1;
static int g_ctxCol = 0;
static int g_tab = 0;
static bool g_openSettings = false;
static std::string g_toast;
static double g_toastUntil = 0.0;
static std::atomic<bool> g_exporting(false);
static std::atomic<int> g_exportResult(0);

static void Toast(const std::string& m) { g_toast = m; g_toastUntil = ImGui::GetTime() + 2.8; }

static void SplitTokens(const char* s, std::vector<std::string>& inc, std::vector<std::string>& exc)
{
    inc.clear(); exc.clear();
    std::string cur;
    std::string str = Lower(s);
    str.push_back(' ');
    for (size_t i = 0; i < str.size(); ++i)
    {
        if (str[i] == ' ')
        {
            if (!cur.empty())
            {
                if (cur[0] == '-' && cur.size() > 1) exc.push_back(cur.substr(1));
                else inc.push_back(cur);
            }
            cur.clear();
        }
        else cur.push_back(str[i]);
    }
}

static bool ParseU64(const char* s, u64& out)
{
    while (*s == ' ') ++s;
    if (!*s) return false;
    char* end = nullptr;
    int base = 10;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) base = 16;
    out = strtoull(s, &end, base);
    return end && end != s;
}

static Filter BuildFilter()
{
    static const u64 kPresetDur[7] = { 0, 0, 3600ULL, 86400ULL, 604800ULL, 2592000ULL, 0 };
    Filter f;
    SplitTokens(g_qName, f.nameInc, f.nameExc);
    SplitTokens(g_qDir, f.dirInc, f.dirExc);
    SplitTokens(g_qExt, f.extInc, f.extExc);
    {
        std::vector<std::string>* lists[2] = { &f.extInc, &f.extExc };
        for (int li = 0; li < 2; ++li)
        {
            std::vector<std::string>& v = *lists[li];
            for (size_t i = 0; i < v.size(); ++i)
                while (!v[i].empty() && (v[i][0] == '.' || v[i][0] == '*')) v[i].erase(0, 1);
            v.erase(std::remove(v.begin(), v.end(), std::string()), v.end());
        }
    }
    f.rInc = g_rInc; f.rExc = g_rExc; f.rAll = g_rAll;
    f.aInc = g_aInc; f.aExc = g_aExc;
    f.kind = g_kind;
    f.sortCol = g_sortCol; f.asc = g_sortAsc;
    u64 now = NowFt();
    if (g_timePreset == 1)
    {
        u64 uptime = (u64)GetTickCount64() * 10000ULL;
        f.tMin = now > uptime ? now - uptime : 0;
    }
    else if (g_timePreset >= 2 && g_timePreset <= 5)
    {
        u64 d = kPresetDur[g_timePreset] * 10000000ULL;
        f.tMin = now > d ? now - d : 0;
    }
    else if (g_timePreset == 6)
    {
        u64 t;
        if (ParseTimeInput(g_qFrom, t)) f.tMin = t;
        if (ParseTimeInput(g_qTo, t)) f.tMax = t;
    }
    f.driveMask = 0;
    if (g_j)
        for (size_t i = 0; i < g_j->drives.size() && i < 26; ++i)
            if (g_driveShow[i]) f.driveMask |= (1u << i);
    return f;
}

static void ResetFilters()
{
    g_qName[0] = g_qDir[0] = g_qExt[0] = g_qFrom[0] = g_qTo[0] = 0;
    g_timePreset = 0;
    g_rInc = g_rExc = g_aInc = g_aExc = 0;
    g_rAll = false;
    g_kind = 0;
    for (int i = 0; i < 26; ++i) g_driveShow[i] = true;
    g_filterDirty = true;
    g_filterStamp = 0;
}

static void PollWorkers()
{
    std::shared_ptr<Journal> nj;
    {
        Guard g(g_scan.lk);
        nj = g_scan.pending;
        g_scan.pending.reset();
    }
    if (nj)
    {
        g_j = nj;
        g_view.clear();
        g_sel = -1;
        for (int i = 0; i < 26; ++i) g_driveShow[i] = true;
        g_filterDirty = true;
        g_filterStamp = 0;
        int okCount = 0;
        for (size_t i = 0; i < nj->drives.size(); ++i) if (nj->drives[i].ok) ++okCount;
        if (!nj->error.empty()) Toast("Scan failed");
        else Toast("Scanned " + FmtNum(nj->recs.size()) + " records from " + std::to_string(okCount) + " drive(s)");
    }
    std::vector<uint32_t>* fr = nullptr;
    {
        Guard g(g_fLock);
        fr = g_fPending;
        g_fPending = nullptr;
    }
    if (fr)
    {
        g_view.swap(*fr);
        delete fr;
        g_sel = -1;
    }
    if (g_filterDirty && g_j && g_j->error.empty() && ImGui::GetTime() - g_filterStamp > 0.12)
    {
        StartFilter(BuildFilter());
        g_filterDirty = false;
    }
    int er = g_exportResult.exchange(0);
    if (er > 0) Toast("Exported " + FmtNum((u64)er) + " rows");
    else if (er < 0) Toast("Export failed");
}

static void MarkFilter() { g_filterDirty = true; g_filterStamp = ImGui::GetTime(); }

static std::string RecFullPath(const Journal& J, const Rec& r)
{
    const std::string& d = J.dirs[r.dirIdx];
    std::string name(J.Name(r));
    if (!d.empty() && d.back() == '\\') return d + name;
    return d + "\\" + name;
}

static void CopyText(const std::string& s, const char* toast)
{
    ImGui::SetClipboardText(s.c_str());
    Toast(toast);
}

static void OpenLocation(const std::string& path)
{
    std::wstring p = Widen(path);
    if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) { Toast("File no longer exists"); return; }
    std::wstring args = L"/select,\"" + p + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

static bool PickSaveFile(HWND hwnd, const wchar_t* def, std::wstring& out)
{
    wchar_t file[MAX_PATH];
    wcsncpy(file, def, MAX_PATH - 1);
    file[MAX_PATH - 1] = 0;
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = L"CSV file (*.csv)\0*.csv\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"csv";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_DONTADDTORECENT;
    if (!GetSaveFileNameW(&ofn)) return false;
    out = file;
    return true;
}

static std::string CsvEsc(const std::string& s)
{
    if (s.find_first_of(",\"\r\n") == std::string::npos) return s;
    std::string o = "\"";
    for (size_t i = 0; i < s.size(); ++i) { if (s[i] == '"') o += "\"\""; else o += s[i]; }
    return o + "\"";
}

static void ExportWorker(std::wstring path, std::shared_ptr<Journal> jp, std::vector<uint32_t> idx)
{
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) { g_exportResult = -1; g_exporting = false; return; }
    fwrite("\xEF\xBB\xBF", 1, 3, f);
    fputs("USN,TimestampUTC,Reason,ReasonHex,FileName,Directory,FullPath,Attributes,AttributesHex,FRN,ParentFRN,SourceInfo,SecurityId\r\n", f);
    const Journal& J = *jp;
    std::string line;
    for (size_t i = 0; i < idx.size(); ++i)
    {
        const Rec& r = J.recs[idx[i]];
        char hexr[16], hexa[16];
        snprintf(hexr, sizeof(hexr), "0x%08X", r.reason);
        snprintf(hexa, sizeof(hexa), "0x%08X", r.attrs);
        line = std::to_string(r.usn) + "," + CsvEsc(FmtIso(r.ts)) + "," + CsvEsc(FlagNames(r.reason, kReason, kReasonN)) + "," + hexr + "," +
               CsvEsc(std::string(J.Name(r))) + "," + CsvEsc(J.dirs[r.dirIdx]) + "," + CsvEsc(RecFullPath(J, r)) + "," +
               CsvEsc(FlagNames(r.attrs, kAttr, kAttrN)) + "," + hexa + "," + Hex64(r.frn) + "," + Hex64(r.parent) + "," +
               CsvEsc(FlagNames(r.src, kSource, kSourceN)) + "," + std::to_string(r.sec) + "\r\n";
        fputs(line.c_str(), f);
    }
    fclose(f);
    g_exportResult = (int)idx.size();
    g_exporting = false;
}

static void StartExport(HWND hwnd)
{
    if (!g_j || g_view.empty()) { Toast("Nothing to export"); return; }
    if (g_exporting.exchange(true)) return;
    std::wstring path;
    if (!PickSaveFile(hwnd, L"usn_export.csv", path)) { g_exporting = false; return; }
    std::shared_ptr<Journal> jp = g_j;
    std::vector<uint32_t> idx = g_view;
    Toast("Exporting " + FmtNum(idx.size()) + " rows...");
    RunAsync([path, jp, idx]() { ExportWorker(path, jp, idx); });
}

static bool g_infoOpenReq = false;
static u64 g_infoFrn = 0;
static int g_infoDrive = 0;
static std::string g_infoName, g_infoNameLow, g_infoPath;
static bool g_infoSameName = false;
static std::vector<uint32_t> g_infoList;
static int g_infoSortCol = 1;
static bool g_infoAsc = false;

static void SortInfoList()
{
    if (!g_j) return;
    const Journal& J = *g_j;
    int sc = g_infoSortCol;
    bool asc = g_infoAsc;
    std::stable_sort(g_infoList.begin(), g_infoList.end(), [&](uint32_t a, uint32_t b)
    {
        const Rec& x = J.recs[a];
        const Rec& y = J.recs[b];
        int c = 0;
        switch (sc)
        {
        case 0: c = x.usn < y.usn ? -1 : (x.usn > y.usn ? 1 : 0); break;
        case 1: c = x.ts < y.ts ? -1 : (x.ts > y.ts ? 1 : 0); break;
        case 2: c = x.reason < y.reason ? -1 : (x.reason > y.reason ? 1 : 0); break;
        case 3:
        {
            std::string_view nx(J.namesLow.data() + x.nameOff, x.nameLen), ny(J.namesLow.data() + y.nameOff, y.nameLen);
            c = nx.compare(ny);
            break;
        }
        case 4: c = J.dirsLow[x.dirIdx].compare(J.dirsLow[y.dirIdx]); break;
        case 5: c = x.attrs < y.attrs ? -1 : (x.attrs > y.attrs ? 1 : 0); break;
        case 6: c = x.frn < y.frn ? -1 : (x.frn > y.frn ? 1 : 0); break;
        case 7: c = x.parent < y.parent ? -1 : (x.parent > y.parent ? 1 : 0); break;
        case 8: c = x.src < y.src ? -1 : (x.src > y.src ? 1 : 0); break;
        case 9: c = x.sec < y.sec ? -1 : (x.sec > y.sec ? 1 : 0); break;
        default:
        {
            c = J.dirsLow[x.dirIdx].compare(J.dirsLow[y.dirIdx]);
            if (c == 0)
            {
                std::string_view nx(J.namesLow.data() + x.nameOff, x.nameLen), ny(J.namesLow.data() + y.nameOff, y.nameLen);
                c = nx.compare(ny);
            }
            break;
        }
        }
        if (c == 0) c = x.usn < y.usn ? -1 : (x.usn > y.usn ? 1 : 0);
        return asc ? c < 0 : c > 0;
    });
}

static void BuildInfoList()
{
    g_infoList.clear();
    if (!g_j) return;
    const Journal& J = *g_j;
    for (size_t i = 0; i < J.recs.size(); ++i)
    {
        const Rec& r = J.recs[i];
        bool m = (r.frn == g_infoFrn && (int)r.drive == g_infoDrive);
        if (!m && g_infoSameName)
            m = std::string_view(J.namesLow.data() + r.nameOff, r.nameLen) == std::string_view(g_infoNameLow);
        if (m) g_infoList.push_back((uint32_t)i);
    }
    SortInfoList();
}

static void OpenInfo(const Journal& J, const Rec& r)
{
    g_infoFrn = r.frn;
    g_infoDrive = (int)r.drive;
    g_infoName = std::string(J.Name(r));
    g_infoNameLow = Lower(g_infoName);
    g_infoPath = RecFullPath(J, r);
    g_infoSameName = false;
    BuildInfoList();
    g_infoOpenReq = true;
}

static void ReasonCell(u32 reason, bool compact)
{
    float em = ImGui::GetFontSize();
    if (g_set.reasonStyle == 1)
    {
        ImGui::TextUnformatted(FlagNames(reason, kReason, kReasonN).c_str());
        return;
    }
    if (g_set.reasonStyle == 2)
    {
        char b[16];
        snprintf(b, sizeof(b), "0x%08X", reason);
        ImGui::PushFont(g_fontMono);
        ImGui::TextUnformatted(b);
        ImGui::PopFont();
        return;
    }
    int shown = 0, total = 0;
    for (int i = 0; i < kReasonN; ++i) if (reason & kReason[i].mask) ++total;
    int limit = compact ? 2 : 3;
    for (int i = 0; i < kReasonN && shown < limit; ++i)
    {
        if (!(reason & kReason[i].mask)) continue;
        if (shown) ImGui::SameLine(0, em * 0.3f);
        Chip(kReason[i].label, ReasonColor(kReason[i].mask));
        ++shown;
    }
    if (total > shown)
    {
        ImGui::SameLine(0, em * 0.3f);
        std::string more = "+" + std::to_string(total - shown);
        Chip(more.c_str(), kGray);
    }
    if (total == 0) ImGui::TextUnformatted("-");
}

static const char* kColNames[11] = { "USN", "Time", "Reason", "File name", "Directory", "Attributes", "File reference", "Parent reference",
                                     "Source info", "Security ID", "Path" };

static bool ColOn(int c)
{
    switch (c)
    {
    case 0: return g_set.colUsn;
    case 1: return g_set.colTime;
    case 2: return g_set.colReason;
    case 3: return !g_set.combinePath;
    case 4: return !g_set.combinePath;
    case 5: return g_set.colAttr;
    case 6: return g_set.colFrn;
    case 7: return g_set.colParent;
    case 8: return g_set.colSrc;
    case 9: return g_set.colSec;
    case 10: return g_set.combinePath;
    }
    return true;
}

static void DrawRecCell(int c, const Journal& J, const Rec& r)
{
    switch (c)
    {
    case 0:
    {
        char b[32];
        snprintf(b, sizeof(b), "%llu", r.usn);
        ImGui::PushFont(g_fontMono);
        ImGui::TextUnformatted(b);
        ImGui::PopFont();
        break;
    }
    case 1:
        ImGui::TextUnformatted(FmtTime(r.ts).c_str());
        break;
    case 2:
        ReasonCell(r.reason, false);
        if (g_set.reasonStyle == 0 && ImGui::IsItemHovered())
            ImGui::SetTooltip("%s\n0x%08X", FlagNames(r.reason, kReason, kReasonN).c_str(), r.reason);
        break;
    case 3:
        ImGui::PushFont(g_fontSemi);
        ImGui::TextUnformatted(J.names.c_str() + r.nameOff, J.names.c_str() + r.nameOff + r.nameLen);
        ImGui::PopFont();
        break;
    case 4:
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::TextUnformatted(J.dirs[r.dirIdx].c_str());
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) ImGui::SetTooltip("%s", RecFullPath(J, r).c_str());
        break;
    case 5:
    {
        std::string an;
        for (int i = 0; i < kAttrN; ++i)
            if ((r.attrs & kAttr[i].mask) && kAttr[i].mask != 0x80u) { if (!an.empty()) an += " "; an += kAttr[i].label; }
        if (an.empty()) an = "-";
        ImGui::PushStyleColor(ImGuiCol_Text, (r.attrs & 0x10) ? Lighten(Accent(), 0.3f) : kMuted);
        ImGui::TextUnformatted(an.c_str());
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n0x%08X", FlagNames(r.attrs, kAttr, kAttrN).c_str(), r.attrs);
        break;
    }
    case 6:
        ImGui::PushFont(g_fontMono);
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::TextUnformatted(Hex64(r.frn).c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("MFT entry %llu, sequence %llu", r.frn & 0xFFFFFFFFFFFFULL, r.frn >> 48);
        break;
    case 7:
        ImGui::PushFont(g_fontMono);
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::TextUnformatted(Hex64(r.parent).c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
        break;
    case 8:
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::TextUnformatted(r.src ? FlagNames(r.src, kSource, kSourceN).c_str() : "-");
        ImGui::PopStyleColor();
        break;
    case 9:
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::Text("%u", r.sec);
        ImGui::PopStyleColor();
        break;
    case 10:
    {
        const std::string& d = J.dirs[r.dirIdx];
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::TextUnformatted(d.c_str());
        if (d.empty() || d.back() != '\\')
        {
            ImGui::SameLine(0, 0);
            ImGui::TextUnformatted("\\");
        }
        ImGui::PopStyleColor();
        ImGui::SameLine(0, 0);
        ImGui::PushFont(g_fontSemi);
        ImGui::TextUnformatted(J.names.c_str() + r.nameOff, J.names.c_str() + r.nameOff + r.nameLen);
        ImGui::PopFont();
        break;
    }
    }
}

struct ColLayout
{
    int vis[11];
    int nvis;
    unsigned id;
};

static ColLayout BuildColLayout()
{
    ColLayout L;
    L.nvis = 0;
    unsigned h = 17u;
    for (int i = 0; i < 11; ++i)
    {
        int c = g_set.colOrder[i];
        if (c < 0 || c > 10 || !ColOn(c)) continue;
        L.vis[L.nvis++] = c;
        h = h * 31u + (unsigned)(c + 1);
    }
    if (L.nvis == 0) { g_set.colTime = true; L.vis[0] = 1; L.nvis = 1; h = h * 31u + 2u; }
    L.id = h;
    return L;
}

static void SetupColumns(const ColLayout& L, float em, int sortCol, bool sortAsc)
{
    static const float kColW[11] = { 10, 19, 24, 15, 30, 12, 12, 12, 9, 6, 46 };
    for (int k = 0; k < L.nvis; ++k)
    {
        int c = L.vis[k];
        ImGuiTableColumnFlags cf = ImGuiTableColumnFlags_WidthFixed;
        if (c == sortCol)
            cf |= ImGuiTableColumnFlags_DefaultSort | (sortAsc ? ImGuiTableColumnFlags_PreferSortAscending : ImGuiTableColumnFlags_PreferSortDescending);
        ImGui::TableSetupColumn(kColNames[c], cf, em * kColW[c], (ImGuiID)c);
    }
}

static bool* ColFlagPtr(int c)
{
    switch (c)
    {
    case 0: return &g_set.colUsn;
    case 1: return &g_set.colTime;
    case 2: return &g_set.colReason;
    case 5: return &g_set.colAttr;
    case 6: return &g_set.colFrn;
    case 7: return &g_set.colParent;
    case 8: return &g_set.colSrc;
    case 9: return &g_set.colSec;
    }
    return nullptr;
}

static void MoveCol(int from, int to)
{
    if (from == to || from < 0 || to < 0 || from > 10 || to > 10) return;
    int v = g_set.colOrder[from];
    if (from < to) for (int i = from; i < to; ++i) g_set.colOrder[i] = g_set.colOrder[i + 1];
    else           for (int i = from; i > to; --i) g_set.colOrder[i] = g_set.colOrder[i - 1];
    g_set.colOrder[to] = v;
}

static void ColumnsButton(const char* popupId)
{
    float em = ImGui::GetFontSize();
    if (ImGui::Button("Columns")) ImGui::OpenPopup(popupId);
    if (!ImGui::BeginPopup(popupId)) return;

    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::TextUnformatted("Tick to show  |  drag a row or use the arrows to reorder");
    ImGui::PopStyleColor();
    ImGui::Separator();

    std::vector<int> pos;
    for (int i = 0; i < 11; ++i)
    {
        int c = g_set.colOrder[i];
        bool applicable = (c == 3 || c == 4) ? !g_set.combinePath : (c == 10 ? g_set.combinePath : true);
        if (applicable) pos.push_back(i);
    }
    int mvFrom = -1, mvTo = -1;
    for (size_t k = 0; k < pos.size(); ++k)
    {
        int p = pos[k];
        int c = g_set.colOrder[p];
        ImGui::PushID(p);
        bool* fp = ColFlagPtr(c);
        bool always = true;
        ImGui::BeginDisabled(fp == nullptr);
        ImGui::Checkbox("##vis", fp ? fp : &always);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::Selectable(kColNames[c], false, 0, ImVec2(em * 10, 0));
        if (ImGui::BeginDragDropSource())
        {
            ImGui::SetDragDropPayload("USNCOL", &p, sizeof(int));
            ImGui::TextUnformatted(kColNames[c]);
            ImGui::EndDragDropSource();
        }
        if (ImGui::BeginDragDropTarget())
        {
            if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload("USNCOL"))
            {
                mvFrom = *(const int*)pl->Data;
                mvTo = p;
            }
            ImGui::EndDragDropTarget();
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(k == 0);
        if (ImGui::ArrowButton("##up", ImGuiDir_Up)) { mvFrom = p; mvTo = pos[k - 1]; }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(k + 1 >= pos.size());
        if (ImGui::ArrowButton("##dn", ImGuiDir_Down)) { mvFrom = p; mvTo = pos[k + 1]; }
        ImGui::EndDisabled();
        ImGui::PopID();
    }
    if (mvFrom >= 0 && mvTo >= 0) MoveCol(mvFrom, mvTo);

    ImGui::Separator();
    ImGui::Checkbox("Combine directory and file name", &g_set.combinePath);
    if (ImGui::SmallButton("Reset order"))
    {
        Settings d;
        for (int i = 0; i < 11; ++i) g_set.colOrder[i] = d.colOrder[i];
    }
    ImGui::EndPopup();
}

static void DrawInfoPopup()
{
    static const char* kPopup = "File history###infopopup";
    if (g_infoOpenReq) { ImGui::OpenPopup(kPopup); g_infoOpenReq = false; }
    if (!g_j) return;
    float em = ImGui::GetFontSize();
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x * 0.82f, vp->WorkSize.y * 0.8f), ImGuiCond_Appearing);
    bool open = true;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em * 1.5f, em * 1.2f));
    bool visible = ImGui::BeginPopupModal(kPopup, &open, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse);
    ImGui::PopStyleVar();
    if (!visible) return;

    const Journal& J = *g_j;
    u64 first = 0, last = 0;
    for (size_t i = 0; i < g_infoList.size(); ++i)
    {
        const Rec& r = J.recs[g_infoList[i]];
        if (!first || r.ts < first) first = r.ts;
        if (r.ts > last) last = r.ts;
    }
    bool exists = GetFileAttributesW(Widen(g_infoPath).c_str()) != INVALID_FILE_ATTRIBUTES;

    ImGui::PushFont(g_fontSemi);
    ImGui::TextUnformatted(g_infoName.c_str());
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::TextUnformatted(g_infoPath.c_str());
    ImGui::PopStyleColor();

    CardBegin("##istrip", ImVec2(0, em * 4.3f));
    {
        auto item = [&](const char* label, const std::string& val, const ImVec4* c)
        {
            ImGui::BeginGroup();
            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
            ImGui::TextUnformatted(label);
            ImGui::PopStyleColor();
            if (c) ImGui::PushStyleColor(ImGuiCol_Text, *c);
            ImGui::PushFont(g_fontSemi);
            ImGui::TextUnformatted(val.c_str());
            ImGui::PopFont();
            if (c) ImGui::PopStyleColor();
            ImGui::EndGroup();
        };
        const ImVec4 yes = kGreen, no = kRed;
        item("File exists", exists ? "Yes" : "No", exists ? &yes : &no);
        ImGui::SameLine(0, em * 3.0f);
        item("First seen in USN", first ? FmtTime(first) : "-", nullptr);
        ImGui::SameLine(0, em * 3.0f);
        item("Last seen in USN", last ? FmtTime(last) : "-", nullptr);
        ImGui::SameLine(0, em * 3.0f);
        item("Events", FmtNum(g_infoList.size()), nullptr);
    }
    CardEnd();

    if (ImGui::Checkbox("Include other files with the same name", &g_infoSameName)) BuildInfoList();
    ImGui::SameLine();
    if (ImGui::Button(Ico(IC_COPY, "Copy path").c_str())) CopyText(g_infoPath, "Path copied");
    ImGui::SameLine();
    if (ImGui::Button(Ico(IC_FOLDER, "Open location").c_str())) OpenLocation(g_infoPath);
    ImGui::SameLine();
    ColumnsButton("##hcolmenu");

    ColLayout L = BuildColLayout();
    char histId[32];
    snprintf(histId, sizeof(histId), "##hist%u", L.id);
    ImGuiTableFlags htf = ImGuiTableFlags_Resizable | ImGuiTableFlags_Sortable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX |
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_BordersV | ImGuiTableFlags_SizingFixedFit;
    if (ImGui::BeginTable(histId, L.nvis, htf, ImVec2(0, ImGui::GetContentRegionAvail().y)))
    {
        SetupColumns(L, em, g_infoSortCol, g_infoAsc);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        if (ImGuiTableSortSpecs* sp = ImGui::TableGetSortSpecs())
        {
            if (sp->SpecsDirty)
            {
                if (sp->SpecsCount > 0)
                {
                    g_infoSortCol = (int)sp->Specs[0].ColumnUserID;
                    g_infoAsc = sp->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
                    SortInfoList();
                }
                sp->SpecsDirty = false;
            }
        }
        ImGuiListClipper clipper;
        clipper.Begin((int)g_infoList.size());
        while (clipper.Step())
        {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
            {
                const Rec& r = J.recs[g_infoList[(size_t)row]];
                ImGui::TableNextRow();
                ImGui::PushID(row);
                for (int k = 0; k < L.nvis; ++k)
                {
                    ImGui::TableSetColumnIndex(k);
                    DrawRecCell(L.vis[k], J, r);
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }

    if (!open) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

static void DrawSettings()
{
    if (g_openSettings) { ImGui::OpenPopup("Settings###settings"); g_openSettings = false; }
    float em = ImGui::GetFontSize();
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    bool open = true;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em * 1.6f, em * 1.3f));
    bool visible = ImGui::BeginPopupModal("Settings###settings", &open, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleVar();
    if (!visible) return;

    ImGui::Dummy(ImVec2(em * 32, 0));
    ImGui::SeparatorText("Time");
    ImGui::RadioButton("UTC", &g_set.zoneMode, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Local time", &g_set.zoneMode, 1);
    ImGui::RadioButton("12-hour (regular)      2:30 PM", &g_set.clockMode, 0);
    ImGui::RadioButton("24-hour (military)     14:30", &g_set.clockMode, 1);
    ImGui::SetNextItemWidth(em * 14);
    ImGui::Combo("Date format", &g_set.dateFmt, "YYYY-MM-DD\0MM/DD/YYYY\0DD/MM/YYYY\0DD MMM YYYY\0");
    ImGui::SetNextItemWidth(em * 14);
    ImGui::Combo("Precision", &g_set.precision, "Seconds\0Milliseconds\0100 ns (7 digits)\0");
    ImGui::Checkbox("Show zone label", &g_set.showZone);
    ImGui::PushFont(g_fontSemi);
    ImGui::PushStyleColor(ImGuiCol_Text, Lighten(Accent(), 0.3f));
    ImGui::Text("Preview: %s", FmtTime(NowFt()).c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();

    ImGui::SeparatorText("Table");
    ImGui::SetNextItemWidth(em * 14);
    ImGui::Combo("Reason display", &g_set.reasonStyle, "Colored chips\0Flag names (FILE_CREATE|CLOSE)\0Hex value\0");
    ImGui::SetNextItemWidth(em * 14);
    if (ImGui::Combo("Row density", &g_set.density, "Compact\0Comfortable\0Spacious\0")) g_themeDirty = true;
    if (ImGui::Checkbox("Alternate row shading", &g_set.zebra)) g_themeDirty = true;

    ImGui::SeparatorText("Appearance");
    ImGui::TextUnformatted("Accent");
    ImGui::SameLine();
    for (int i = 0; i < 6; ++i)
    {
        ImGui::PushID(i);
        if (ImGui::ColorButton("##acc", kPresets[i], ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoBorder, ImVec2(em * 1.5f, em * 1.5f)))
        {
            g_set.accentIdx = i;
            g_themeDirty = true;
        }
        if (g_set.accentIdx == i)
            ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin() - ImVec2(2, 2), ImGui::GetItemRectMax() + ImVec2(2, 2), U32(Col(255, 255, 255)),
                                                em * 0.4f, 0, 2.0f);
        ImGui::PopID();
        ImGui::SameLine();
    }
    {
        unsigned c = g_set.customRgb;
        float c3[3] = { ((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f };
        if (ImGui::ColorEdit3("##custom", c3, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel))
        {
            g_set.customRgb = ((unsigned)(c3[0] * 255.f + 0.5f) << 16) | ((unsigned)(c3[1] * 255.f + 0.5f) << 8) | (unsigned)(c3[2] * 255.f + 0.5f);
            g_set.accentIdx = 6;
            g_themeDirty = true;
        }
    }
    ImGui::SetNextItemWidth(em * 14);
    if (ImGui::SliderInt("UI scale", &g_set.uiScalePct, 80, 160, "%d%%")) g_themeDirty = true;

    ImGui::Dummy(ImVec2(0, em * 0.3f));
    if (ImGui::Button("Reset to defaults", ImVec2(em * 9, 0))) { g_set = Settings(); g_themeDirty = true; }
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - em * 7);
    if (AccentButton("Done", ImVec2(em * 7, 0))) open = false;
    if (!open) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

static bool ToggleChip(const char* id, const char* label, bool& on, const ImVec4& col, bool enabled, const std::string& tip)
{
    float em = ImGui::GetFontSize();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 ts = ImGui::CalcTextSize(label);
    ImVec2 pad(em * 0.85f, em * 0.25f);
    ImVec2 sz(ts.x + pad.x * 2, ts.y + pad.y * 2);
    FlowPlace(sz.x);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushID(id);
    bool clicked = ImGui::InvisibleButton("##tg", sz);
    bool hov = ImGui::IsItemHovered();
    ImGui::PopID();
    bool changed = false;
    if (clicked && enabled) { on = !on; changed = true; }
    float r = sz.y * 0.5f;
    if (!enabled)
    {
        dl->AddRect(p, p + sz, U32(Col(255, 255, 255, 25)), r, 0, 1.0f);
        dl->AddText(ImVec2(p.x + pad.x, p.y + pad.y), U32(Col(255, 255, 255, 70)), label);
    }
    else if (on)
    {
        dl->AddRectFilled(p, p + sz, U32(WithA(col, 0.26f)), r);
        dl->AddRect(p, p + sz, U32(WithA(col, 0.9f)), r, 0, 1.0f);
        dl->AddText(ImVec2(p.x + pad.x, p.y + pad.y), U32(Lighten(col, 0.25f)), label);
    }
    else
    {
        dl->AddRectFilled(p, p + sz, hov ? U32(Col(255, 255, 255, 14)) : 0, r);
        dl->AddRect(p, p + sz, U32(Col(255, 255, 255, 40)), r, 0, 1.0f);
        dl->AddText(ImVec2(p.x + pad.x, p.y + pad.y), U32(hov ? Col(220, 224, 235) : kMuted), label);
    }
    if (hov && !tip.empty()) ImGui::SetTooltip("%s", tip.c_str());
    return changed;
}

static bool DrawFilterPanel(float em)
{
    bool ch = false;
    const Journal& J = *g_j;

    ImGui::PushFont(g_fontSemi);
    ImGui::TextUnformatted("Filters");
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - ImGui::CalcTextSize("Reset").x - ImGui::GetStyle().FramePadding.x * 2);
    if (ImGui::SmallButton("Reset")) { ResetFilters(); ch = true; }

    float fw = -1.0f;
    ImGui::SetNextItemWidth(fw);
    if (ImGui::InputTextWithHint("##qname", "File name  (space = AND, -x = exclude)", g_qName, sizeof(g_qName))) ch = true;
    ImGui::SetNextItemWidth(fw);
    if (ImGui::InputTextWithHint("##qdir", "Directory contains...", g_qDir, sizeof(g_qDir))) ch = true;
    ImGui::SetNextItemWidth(fw);
    if (ImGui::InputTextWithHint("##qext", "Extension  (exe dll, -tmp = exclude)", g_qExt, sizeof(g_qExt))) ch = true;

    ImGui::SeparatorText("Drives");
    {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, em * 0.35f));
        FlowStart();
        for (size_t i = 0; i < J.drives.size() && i < 26; ++i)
        {
            const DriveInfo& D = J.drives[i];
            std::string tip = D.ok ? (D.volume + "  -  " + FmtNum(D.recCount) + " records") : (D.volume + "  -  " + D.error);
            if (ToggleChip(D.volume.c_str(), D.volume.c_str(), g_driveShow[i], Accent(), D.ok, tip)) ch = true;
        }
        ImGui::PopStyleVar();
    }

    ImGui::SeparatorText("Time range");
    ImGui::SetNextItemWidth(fw);
    if (ImGui::Combo("##tp", &g_timePreset, "All time\0Since last boot\0Last hour\0Last 24 hours\0Last 7 days\0Last 30 days\0Custom range\0")) ch = true;
    if (g_timePreset == 6)
    {
        ImGui::SetNextItemWidth(fw);
        if (ImGui::InputTextWithHint("##tf", "From  YYYY-MM-DD HH:MM:SS", g_qFrom, sizeof(g_qFrom))) ch = true;
        ImGui::SetNextItemWidth(fw);
        if (ImGui::InputTextWithHint("##tt", "To  YYYY-MM-DD HH:MM:SS", g_qTo, sizeof(g_qTo))) ch = true;
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::TextUnformatted(g_set.zoneMode == 1 ? "Interpreted as local time" : "Interpreted as UTC");
        ImGui::PopStyleColor();
    }

    ImGui::SeparatorText("Reason");
    {
        if (ImGui::RadioButton("Any of", !g_rAll)) { g_rAll = false; ch = true; }
        ImGui::SameLine();
        if (ImGui::RadioButton("All of", g_rAll)) { g_rAll = true; ch = true; }
        ImGui::SameLine();
        if (ImGui::SmallButton("Clear")) { g_rInc = g_rExc = 0; ch = true; }
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, em * 0.35f));
        FlowStart();
        for (int i = 0; i < kReasonN; ++i)
        {
            int bit = kReason[i].mask == 0x80000000u ? 31 : (int)(std::log2((double)kReason[i].mask) + 0.5);
            char tip[256];
            snprintf(tip, sizeof(tip), "USN_REASON_%s  (0x%08X)\n%s\n%s records", kReason[i].name, kReason[i].mask, kReason[i].desc,
                     FmtNum(J.reasonCount[bit]).c_str());
            if (TriChip(kReason[i].name, kReason[i].label, kReason[i].mask, g_rInc, g_rExc, ReasonColor(kReason[i].mask), tip)) ch = true;
        }
        ImGui::PopStyleVar();
    }

    ImGui::SeparatorText("Type");
    ImGui::SetNextItemWidth(fw);
    if (ImGui::Combo("##kind", &g_kind, "Files and directories\0Files only\0Directories only\0")) ch = true;

    if (ImGui::CollapsingHeader("File attributes"))
    {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, em * 0.35f));
        FlowStart();
        for (int i = 0; i < kAttrN; ++i)
        {
            char tip[160];
            snprintf(tip, sizeof(tip), "FILE_ATTRIBUTE_%s  (0x%08X)\n%s", kAttr[i].name, kAttr[i].mask, kAttr[i].desc);
            if (TriChip(kAttr[i].name, kAttr[i].label, kAttr[i].mask, g_aInc, g_aExc, kBlue, tip)) ch = true;
        }
        ImGui::PopStyleVar();
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::TextUnformatted("Included attributes must all be present.");
        ImGui::PopStyleColor();
    }
    return ch;
}

static void DrawRecordsTab(HWND hwnd, float em)
{
    (void)hwnd;
    const Journal& J = *g_j;
    ImGuiStyle& st = ImGui::GetStyle();
    float availY = ImGui::GetContentRegionAvail().y - ImGui::GetTextLineHeightWithSpacing() - st.ItemSpacing.y;

    if (g_set.showFilters)
    {
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, em * 0.85f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em * 1.0f, em * 0.8f));
        ImGui::BeginChild("##filters", ImVec2(em * 22.5f, availY), ImGuiChildFlags_Borders);
        if (DrawFilterPanel(em)) MarkFilter();
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::SameLine();
    }

    CardBegin("##tablecard", ImVec2(0, availY));

    std::string fl = Ico(IC_SEARCH, g_set.showFilters ? "Hide filters" : "Show filters");
    if (ImGui::Button(fl.c_str())) g_set.showFilters = !g_set.showFilters;
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    if (g_fBusy.load()) ImGui::TextUnformatted("Filtering...");
    else ImGui::Text("%s Records", FmtNum(g_view.size()).c_str());
    ImGui::PopStyleColor();

    float colsW = BtnW("Columns"), cwid = em * 7.0f, zwid = em * 5.5f;
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - st.WindowPadding.x - colsW - cwid - zwid - st.ItemSpacing.x * 2);
    ColumnsButton("##colmenu");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(cwid);
    ImGui::Combo("##clock", &g_set.clockMode, "12-hour\00024-hour\0");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(zwid);
    ImGui::Combo("##zone", &g_set.zoneMode, "UTC\0Local\0");

    ImGuiTableFlags tf = ImGuiTableFlags_Resizable | ImGuiTableFlags_Sortable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX |
                         ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_BordersV | ImGuiTableFlags_SizingFixedFit;
    ColLayout L = BuildColLayout();
    const int* vis = L.vis;
    const int nvis = L.nvis;
    char tableId[32];
    snprintf(tableId, sizeof(tableId), "##usn%u", L.id);
    if (ImGui::BeginTable(tableId, nvis, tf, ImVec2(0, ImGui::GetContentRegionAvail().y)))
    {
        SetupColumns(L, em, g_sortCol, g_sortAsc);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        if (ImGuiTableSortSpecs* sp = ImGui::TableGetSortSpecs())
        {
            if (sp->SpecsDirty)
            {
                if (sp->SpecsCount > 0)
                {
                    g_sortCol = (int)sp->Specs[0].ColumnUserID;
                    g_sortAsc = sp->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
                }
                MarkFilter();
                sp->SpecsDirty = false;
            }
        }

        ImGuiListClipper clipper;
        clipper.Begin((int)g_view.size());
        while (clipper.Step())
        {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
            {
                const Rec& r = J.recs[g_view[(size_t)row]];
                ImGui::TableNextRow();
                ImGui::PushID(row);

                for (int k = 0; k < nvis; ++k)
                {
                    int c = vis[k];
                    ImGui::TableSetColumnIndex(k);
                    if (k == 0)
                    {
                        ImVec2 sp = ImGui::GetCursorPos();
                        if (ImGui::Selectable("##sel", g_sel == row, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap))
                            g_sel = row;
                        if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
                        {
                            int hk = ImGui::TableGetHoveredColumn();
                            g_ctxCol = (hk >= 0 && hk < nvis) ? vis[hk] : -1;
                            g_sel = row;
                        }
                        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0)) OpenInfo(J, r);

                        if (ImGui::BeginPopupContextItem("##ctx"))
                        {
                            std::string full = RecFullPath(J, r);
                            std::string nm(J.Name(r));
                            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
                            ImGui::TextUnformatted(nm.c_str());
                            ImGui::PopStyleColor();
                            ImGui::Separator();
                            int cc = g_ctxCol;
                            if (cc >= 0 && cc < 11)
                            {
                                std::string lbl = std::string("Copy column: ") + kColNames[cc];
                                if (ImGui::MenuItem(Ico(IC_COPY, lbl.c_str()).c_str()))
                                {
                                    std::string v;
                                    switch (cc)
                                    {
                                    case 0: v = std::to_string(r.usn); break;
                                    case 1: v = FmtTime(r.ts); break;
                                    case 2: v = FlagNames(r.reason, kReason, kReasonN); break;
                                    case 3: v = nm; break;
                                    case 4: v = J.dirs[r.dirIdx]; break;
                                    case 5: v = FlagNames(r.attrs, kAttr, kAttrN); break;
                                    case 6: v = Hex64(r.frn); break;
                                    case 7: v = Hex64(r.parent); break;
                                    case 8: v = FlagNames(r.src, kSource, kSourceN); break;
                                    case 9: v = std::to_string(r.sec); break;
                                    default: v = full; break;
                                    }
                                    CopyText(v, "Copied");
                                }
                            }
                            if (ImGui::BeginMenu("Copy"))
                            {
                                if (ImGui::MenuItem("Full path")) CopyText(full, "Path copied");
                                if (ImGui::MenuItem("File name")) CopyText(nm, "Name copied");
                                if (ImGui::MenuItem("Directory")) CopyText(J.dirs[r.dirIdx], "Directory copied");
                                if (ImGui::MenuItem("USN")) CopyText(std::to_string(r.usn), "USN copied");
                                if (ImGui::MenuItem("Time (as shown)")) CopyText(FmtTime(r.ts), "Time copied");
                                if (ImGui::MenuItem("Time (UTC, 100 ns)")) CopyText(FmtIso(r.ts), "Time copied");
                                if (ImGui::MenuItem("Reason (flag names)")) CopyText(FlagNames(r.reason, kReason, kReasonN), "Reason copied");
                                if (ImGui::MenuItem("Attributes")) CopyText(FlagNames(r.attrs, kAttr, kAttrN), "Attributes copied");
                                if (ImGui::MenuItem("File reference")) CopyText(Hex64(r.frn), "FRN copied");
                                if (ImGui::MenuItem("Parent reference")) CopyText(Hex64(r.parent), "Parent FRN copied");
                                ImGui::Separator();
                                if (ImGui::MenuItem("Entire row (tab separated)"))
                                    CopyText(std::to_string(r.usn) + "\t" + FmtIso(r.ts) + "\t" + FlagNames(r.reason, kReason, kReasonN) + "\t" + full + "\t" +
                                                 FlagNames(r.attrs, kAttr, kAttrN) + "\t" + Hex64(r.frn) + "\t" + Hex64(r.parent),
                                             "Row copied");
                                ImGui::EndMenu();
                            }
                            ImGui::Separator();
                            if (ImGui::MenuItem(Ico(IC_HISTORY, "File history / info").c_str())) OpenInfo(J, r);
                            if (ImGui::MenuItem(Ico(IC_FOLDER, "Open file location").c_str())) OpenLocation(full);
                            ImGui::Separator();
                            if (ImGui::MenuItem("Filter: only this directory"))
                            {
                                snprintf(g_qDir, sizeof(g_qDir), "%s", J.dirs[r.dirIdx].c_str());
                                MarkFilter();
                            }
                            if (ImGui::MenuItem("Filter: this file name"))
                            {
                                snprintf(g_qName, sizeof(g_qName), "%s", nm.c_str());
                                MarkFilter();
                            }
                            if (ImGui::MenuItem("Filter: this extension"))
                            {
                                size_t dot = nm.rfind('.');
                                snprintf(g_qExt, sizeof(g_qExt), "%s", dot == std::string::npos ? "" : nm.substr(dot + 1).c_str());
                                MarkFilter();
                            }
                            ImGui::EndPopup();
                        }
                        ImGui::SetCursorPos(sp);
                    }
                    DrawRecCell(c, J, r);
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    CardEnd();

    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    if (!g_toast.empty() && ImGui::GetTime() < g_toastUntil)
    {
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, Lighten(Accent(), 0.3f));
        ImGui::TextUnformatted(g_toast.c_str());
    }
    else
    {
        int okCount = 0;
        for (size_t i = 0; i < J.drives.size(); ++i) if (J.drives[i].ok) ++okCount;
        ImGui::Text("%d drive(s) scanned  |  %s total records  |  scan time %.1f s", okCount, FmtNum(J.recs.size()).c_str(), J.scanSeconds);
    }
    ImGui::PopStyleColor();
    const char* hint = "Right-click: copy / file history / filters   |   Double-click: file history";
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - st.WindowPadding.x - ImGui::CalcTextSize(hint).x);
    ImGui::PushStyleColor(ImGuiCol_Text, Col(96, 102, 118));
    ImGui::TextUnformatted(hint);
    ImGui::PopStyleColor();
}

static const char* kIntegrityRows[10] = { "Journal volume", "Journal ID", "Oldest record time", "Newest record time", "Amount of records",
                                          "Max size", "Allocation delta", "Scan time", "$J modified time", "$Max modified time" };

static std::string IntegrityCell(int row, const DriveInfo& D, bool& bad)
{
    bad = false;
    if (row == 0) return D.volume + (D.fsName.empty() ? std::string() : ("  (" + D.fsName + ")"));
    if (!D.ok)
    {
        if (row == 1) { bad = true; return D.error; }
        return "-";
    }
    char b[48];
    switch (row)
    {
    case 1: return Hex64(D.id);
    case 2: return D.oldestTs ? FmtTime(D.oldestTs) : "-";
    case 3: return D.newestTs ? FmtTime(D.newestTs) : "-";
    case 4: return FmtNum(D.recCount);
    case 5: return FmtBytes(D.maxSize);
    case 6: return FmtBytes(D.allocDelta);
    case 7: snprintf(b, sizeof(b), "%.1f s", D.scanSeconds); return b;
    case 8:
    {
        u64 t = D.meta.apiJ.ok ? D.meta.apiJ.w : (D.meta.ok ? D.meta.siM : 0);
        return t ? FmtTime(t) : "unavailable";
    }
    default:
    {
        u64 t = D.meta.apiMax.ok ? D.meta.apiMax.w : (D.meta.ok ? D.meta.siM : 0);
        return t ? FmtTime(t) : "unavailable";
    }
    }
}

static void DrawIntegrityTab(float em)
{
    const Journal& J = *g_j;
    CardBegin("##integ", ImVec2(0, 0), true);
    ImGui::PushFont(g_fontSemi);
    ImGui::TextUnformatted("Journal integrity");
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, em * 0.2f));

    int n = (int)J.drives.size();
    if (ImGui::BeginTable("##itab", n + 1, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp))
    {
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, em * 14);
        for (int i = 0; i < n; ++i) ImGui::TableSetupColumn(J.drives[(size_t)i].volume.c_str(), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        for (int row = 0; row < 10; ++row)
        {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
            ImGui::TextUnformatted(kIntegrityRows[row]);
            ImGui::PopStyleColor();
            for (int i = 0; i < n; ++i)
            {
                ImGui::TableSetColumnIndex(i + 1);
                bool bad = false;
                std::string v = IntegrityCell(row, J.drives[(size_t)i], bad);
                if (bad) ImGui::PushStyleColor(ImGuiCol_Text, kRed);
                ImGui::TextUnformatted(v.c_str());
                if (bad) ImGui::PopStyleColor();
            }
        }
        ImGui::EndTable();
    }
    CardEnd();
}

static void DrawLogo(float size)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec4 acc = Accent();
    dl->AddRectFilled(p, p + ImVec2(size, size), U32(WithA(acc, 0.20f)), size * 0.28f);
    dl->AddRect(p, p + ImVec2(size, size), U32(WithA(acc, 0.55f)), size * 0.28f, 0, 1.0f);
    float lx = p.x + size * 0.24f, rx = p.x + size * 0.76f;
    float ys[4] = { 0.30f, 0.45f, 0.60f, 0.75f };
    float ws[4] = { 1.0f, 0.7f, 0.9f, 0.5f };
    for (int i = 0; i < 4; ++i)
    {
        float y = p.y + size * ys[i];
        dl->AddRectFilled(ImVec2(lx, y - size * 0.04f), ImVec2(lx + (rx - lx) * ws[i], y + size * 0.04f), U32(Lighten(acc, i == 0 ? 0.45f : 0.25f)), size * 0.04f);
    }
    ImGui::Dummy(ImVec2(size, size));
}

static void DrawScanning(float em)
{
    int ph = g_scan.phase.load();
    int letter = g_scan.drive.load();
    static const char* kPh[6] = { "Starting...", "Opening volume...", "Mapping directories from the MFT...", "Reading the change journal...",
                                  "Resolving directory paths...", "Reading $UsnJrnl metadata..." };
    std::string title = "Scanning drives";
    if (letter)
        title = std::string("Scanning drive ") + (char)letter + ":  (" + std::to_string(g_scan.driveNo.load()) + " of " +
                std::to_string(g_scan.driveCount.load()) + ")";
    CardBegin("##scan", ImVec2(0, em * 9.5f));
    ImGui::PushFont(g_fontSemi);
    ImGui::TextUnformatted(title.c_str());
    ImGui::PopFont();
    ImGui::TextUnformatted(kPh[Clampi(ph, 0, 5)]);
    if (ph == 3)
    {
        float frac = (float)((double)g_scan.done.load() / (double)std::max<u64>(1, g_scan.total.load()));
        ImGui::ProgressBar(frac > 1.f ? 1.f : frac, ImVec2(-1, em * 0.8f), "");
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::Text("%s records read  |  %d%%", FmtNum(g_scan.recs.load()).c_str(), (int)(frac * 100));
        ImGui::PopStyleColor();
    }
    else
    {
        ImGui::ProgressBar(-1.0f * (float)ImGui::GetTime(), ImVec2(-1, em * 0.8f), "");
        if (ph == 2)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
            ImGui::Text("%s directories mapped", FmtNum(g_scan.dirs.load()).c_str());
            ImGui::PopStyleColor();
        }
    }
    CardEnd();
}

static void DrawUI(HWND hwnd)
{
    if (g_themeDirty) { ApplyTheme(); g_themeDirty = false; }
    PollWorkers();

    ImGuiViewport* vp = ImGui::GetMainViewport();
    {
        ImDrawList* bg = ImGui::GetBackgroundDrawList();
        bg->AddRectFilledMultiColor(vp->Pos, vp->Pos + vp->Size, IM_COL32(13, 15, 20, 255), IM_COL32(13, 15, 20, 255),
                                    IM_COL32(21, 23, 33, 255), IM_COL32(21, 23, 33, 255));
        ImVec4 acc = Accent();
        ImU32 top = U32(WithA(acc, 0.13f)), none = U32(WithA(acc, 0.0f));
        bg->AddRectFilledMultiColor(vp->Pos, vp->Pos + ImVec2(vp->Size.x, 260 * g_scale), top, top, none, none);
    }

    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGuiWindowFlags wf = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                          ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoBackground;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(ImGui::GetFontSize() * 1.8f, ImGui::GetFontSize() * 1.2f));
    ImGui::Begin("##main", nullptr, wf);
    ImGui::PopStyleVar();

    const float em = ImGui::GetFontSize();
    const ImGuiStyle& st = ImGui::GetStyle();
    bool scanning = g_scan.busy.load();

    float y0 = ImGui::GetCursorPosY();
    float logoSz = em * 2.9f;
    DrawLogo(logoSz);
    ImGui::SameLine(0, em * 0.9f);
    ImGui::PushFont(g_fontBig);
    ImGui::SetCursorPosY(y0 + (logoSz - ImGui::GetTextLineHeight()) * 0.5f);
    ImGui::TextUnformatted("USN Journal Parser");
    ImGui::PopFont();

    std::string bExport = Ico(IC_SAVE, "Export CSV");
    std::string bScan = Ico(IC_REFRESH, g_j ? "Rescan" : "Scan");
    std::string bSet = Ico(IC_SETTINGS, "Settings");
    float bw = std::max(BtnW(bExport), std::max(BtnW(bScan), BtnW(bSet)));
    float total = bw * 3 + st.ItemSpacing.x * 2;
    {
        float bx = ImGui::GetWindowWidth() - st.WindowPadding.x - total;
        float by = y0 + (logoSz - ImGui::GetFrameHeight()) * 0.5f;
        float step = bw + st.ItemSpacing.x;

        ImGui::SetCursorPos(ImVec2(bx, by));
        ImGui::BeginDisabled(scanning || !g_j || g_view.empty() || g_exporting.load());
        if (ImGui::Button(bExport.c_str(), ImVec2(bw, 0))) StartExport(hwnd);
        ImGui::EndDisabled();

        ImGui::SetCursorPos(ImVec2(bx + step, by));
        ImGui::BeginDisabled(scanning);
        if (AccentButton(bScan.c_str(), ImVec2(bw, 0))) StartScan();
        ImGui::EndDisabled();

        ImGui::SetCursorPos(ImVec2(bx + step * 2, by));
        if (ImGui::Button(bSet.c_str(), ImVec2(bw, 0))) g_openSettings = true;
    }

    ImGui::SetCursorPosY(y0 + logoSz + st.ItemSpacing.y);

    std::vector<std::string> tabs;
    tabs.push_back(g_j ? ("Records  " + FmtNum(g_j->recs.size())) : std::string("Records"));
    tabs.push_back("Integrity");
    g_tab = PillTabs("##tabs", tabs, g_tab);
    ImGui::Dummy(ImVec2(0, st.ItemSpacing.y * 0.1f));

    if (scanning)
        DrawScanning(em);
    else if (!g_j)
    {
        CardBegin("##empty", ImVec2(0, em * 7.0f));
        ImGui::PushFont(g_fontSemi);
        ImGui::TextUnformatted("No journal loaded");
        ImGui::PopFont();
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::TextUnformatted("Press Scan to read the USN journal of every NTFS drive. Administrator rights are required.");
        ImGui::PopStyleColor();
        CardEnd();
    }
    else if (!g_j->error.empty())
    {
        CardBegin("##err", ImVec2(0, em * 6.0f));
        ImGui::PushFont(g_fontSemi);
        ImGui::TextUnformatted("Scan failed");
        ImGui::PopFont();
        ImGui::PushStyleColor(ImGuiCol_Text, kRed);
        ImGui::TextWrapped("%s", g_j->error.c_str());
        ImGui::PopStyleColor();
        CardEnd();
    }
    else if (g_tab == 0)
        DrawRecordsTab(hwnd, em);
    else
        DrawIntegrityTab(em);

    DrawSettings();
    DrawInfoPopup();

    ImGui::End();
}

static ID3D11Device*           g_dev = nullptr;
static ID3D11DeviceContext*    g_ctx = nullptr;
static IDXGISwapChain*         g_sc = nullptr;
static ID3D11RenderTargetView* g_rtv = nullptr;
static bool g_occluded = false;
static UINT g_resizeW = 0, g_resizeH = 0;

static void CreateRTV()
{
    ID3D11Texture2D* back = nullptr;
    g_sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back);
    if (back) { g_dev->CreateRenderTargetView(back, nullptr, &g_rtv); back->Release(); }
}
static void CleanupRTV() { if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; } }

static bool CreateDeviceD3D(HWND hwnd)
{
    DXGI_SWAP_CHAIN_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL fl;
    const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd,
                                               &g_sc, &g_dev, &fl, &g_ctx);
    if (hr == DXGI_ERROR_UNSUPPORTED)
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd, &g_sc,
                                           &g_dev, &fl, &g_ctx);
    if (FAILED(hr)) return false;
    CreateRTV();
    return true;
}
static void CleanupDeviceD3D()
{
    CleanupRTV();
    if (g_sc)  { g_sc->Release();  g_sc = nullptr; }
    if (g_ctx) { g_ctx->Release(); g_ctx = nullptr; }
    if (g_dev) { g_dev->Release(); g_dev = nullptr; }
}

static LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg)
    {
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED) return 0;
        g_resizeW = (UINT)LOWORD(lParam);
        g_resizeH = (UINT)HIWORD(lParam);
        return 0;
    case WM_GETMINMAXINFO:
    {
        MINMAXINFO* mm = (MINMAXINFO*)lParam;
        mm->ptMinTrackSize.x = (LONG)(1100 * g_scale);
        mm->ptMinTrackSize.y = (LONG)(640 * g_scale);
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static bool FileExistsA(const char* p)
{
    DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static bool IsElevated()
{
    HANDLE t = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
    TOKEN_ELEVATION e;
    DWORD sz = 0;
    BOOL ok = GetTokenInformation(t, TokenElevation, &e, sizeof(e), &sz);
    CloseHandle(t);
    return ok && e.TokenIsElevated;
}

static bool RelaunchElevated()
{
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    SHELLEXECUTEINFOW sei;
    memset(&sei, 0, sizeof(sei));
    sei.cbSize = sizeof(sei);
    sei.lpVerb = L"runas";
    sei.lpFile = exe;
    sei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&sei) != FALSE;
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int)
{
    if (!IsElevated())
    {
        if (RelaunchElevated()) return 0;
        MessageBoxW(nullptr, L"Administrator rights are required to read the USN journal.", L"USN Journal Parser", MB_ICONWARNING);
        return 1;
    }
    EnablePrivilege(L"SeBackupPrivilege");

    ImGui_ImplWin32_EnableDpiAwareness();
    g_scale = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY));
    if (g_scale < 1.0f) g_scale = 1.0f;

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"UsnParserWnd";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowW(wc.lpszClassName, L"USN Journal Parser", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                              (int)(1400 * g_scale), (int)(860 * g_scale), nullptr, nullptr, hInst, nullptr);
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));

    if (!CreateDeviceD3D(hwnd))
    {
        CleanupDeviceD3D();
        UnregisterClassW(wc.lpszClassName, hInst);
        MessageBoxW(nullptr, L"Could not create a Direct3D 11 device.", L"USN Journal Parser", MB_ICONERROR);
        return 1;
    }
    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    const char* fRegular = "C:\\Windows\\Fonts\\segoeui.ttf";
    const char* fSemi = "C:\\Windows\\Fonts\\seguisb.ttf";
    const char* fIcons = "C:\\Windows\\Fonts\\segmdl2.ttf";
    const char* fMono = "C:\\Windows\\Fonts\\consola.ttf";
    float px = 16.0f * g_scale;

    ImFont* body = nullptr;
    if (FileExistsA(fRegular)) body = io.Fonts->AddFontFromFileTTF(fRegular, px);
    if (!body) body = io.Fonts->AddFontDefault();
    if (FileExistsA(fIcons))
    {
        static const ImWchar ranges[] = { 0xE700, 0xE8FF, 0 };
        ImFontConfig cfg;
        cfg.MergeMode = true;
        cfg.PixelSnapH = true;
        cfg.GlyphMinAdvanceX = px * 0.95f;
        if (io.Fonts->AddFontFromFileTTF(fIcons, px * 0.95f, &cfg, ranges)) g_hasIcons = true;
    }
    g_fontSemi = FileExistsA(fSemi) ? io.Fonts->AddFontFromFileTTF(fSemi, px * 1.08f) : nullptr;
    if (!g_fontSemi) g_fontSemi = body;
    g_fontBig = FileExistsA(fSemi) ? io.Fonts->AddFontFromFileTTF(fSemi, px * 1.7f) : nullptr;
    if (!g_fontBig) g_fontBig = body;
    g_fontMono = FileExistsA(fMono) ? io.Fonts->AddFontFromFileTTF(fMono, px * 0.95f) : nullptr;
    if (!g_fontMono) g_fontMono = body;
    io.FontDefault = body;

    ApplyTheme();
    g_themeDirty = false;

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_dev, g_ctx);

    const float clear[4] = { 13 / 255.f, 15 / 255.f, 20 / 255.f, 1.0f };
    StartScan();

    bool done = false;
    while (!done)
    {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;

        if (g_occluded && g_sc->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED)
        {
            Sleep(10);
            continue;
        }
        g_occluded = false;

        if (g_resizeW != 0 && g_resizeH != 0)
        {
            CleanupRTV();
            g_sc->ResizeBuffers(0, g_resizeW, g_resizeH, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeW = g_resizeH = 0;
            CreateRTV();
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        DrawUI(hwnd);

        ImGui::Render();
        g_ctx->OMSetRenderTargets(1, &g_rtv, nullptr);
        g_ctx->ClearRenderTargetView(g_rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        HRESULT hr = g_sc->Present(1, 0);
        g_occluded = (hr == DXGI_STATUS_OCCLUDED);
    }

    ++g_fGen;

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, hInst);
    return 0;
}
