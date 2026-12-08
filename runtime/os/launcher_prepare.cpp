// Preparar el juego (launcher.h, Halo 4, 2026-12-06): the first Jugar after the game is there runs
// AssetForge (a texture converter built separately), packed in the APK as
// lib/arm64-v8a/libassetforge.so: an executable, not a library, which the package manager extracts
// into nativeLibraryDir with execute permission (extractNativeLibs="true"; an app may not run
// files from its data folders). "af-forja preparar" reads the game's folder (externalDir/game) and
// writes every texture, converted the way the runtime converts it on the GPU, into the runtime's
// texture cache (internalDir/texture_cache, MainActivity's XPORT_TEXTURE_CACHE_DIR), started over:
// the textures the game converted while it played go too (AssetForge writes them all). At the end
// it writes assetforge.ok. Its progress comes through a one-line file it replaces every 0.5 s, its
// output goes to externalDir/assetforge.log (adb pull), and a crash in it leaves the launcher up.
// Before it starts the storage is measured, for the launcher's remarks on a slow one.
#if defined(__ANDROID__) && defined(XPORT_SHARED) && XPORT_TITLE_ID == 0x4D530919
#include <stdafx.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fstream>
#include <sstream>
#include "launcher.h"

extern char** environ;

namespace launcher
{
namespace
{
    namespace fs = std::filesystem;
    using Clock = std::chrono::steady_clock;

    // AssetForge's kMarcaPreparado (AssetForge/core/src/cmd.h), what assetforge.ok says. The
    // runtime's texture cache version (graphics_system.cpp, OpenTextureDiskCache) is in it: a new
    // one, or new bytes from AssetForge, change it and the next Jugar prepares again.
    constexpr char kMark[] = "assetforge 1 texturas 9F5B9A73066FCEE3";
    // Free space it asks for once the old cache is gone: textures.pack is a part of the 7.12 GB
    // the PC run wrote (2026-12-05: 12408 of its 27137 records; ASTC and the uncompressed ones are
    // not written on the phone yet), with room to spare for the game's saves and the system.
    constexpr uint64_t kNeeded = 5ull << 30;
    // Writes slower than this (MB/s, 64 MB synced) count as slow storage: eMMC 5.1 writes some
    // 50-200, UFS 2.x some 250-500 and UFS 3-4 a gigabyte or more.
    constexpr double kSlowWrite = 200;
    // What a cache folder can hold: the runtime's and AssetForge's files.
    constexpr const char* kCacheFiles[] = {"assetforge.ok", "textures.pack", "textures.index", "astc.pack", "astc.index",
        "sin_transcodificar.pack", "sin_transcodificar.index", "progreso.txt"};

    struct Prepare
    {
        std::atomic<bool> running{false}, cancel{false};
        std::mutex mutex; // status
        PrepareStatus status;
    };
    Prepare g_prepare;

    fs::path CacheDir() { return fs::path(GetPlatform().internalDir) / "texture_cache"; }
    fs::path MarkFile() { return CacheDir() / "assetforge.ok"; }
    fs::path ProgressFile() { return fs::path(GetPlatform().internalDir) / "assetforge.progress"; }
    fs::path LogFile() { return fs::path(GetPlatform().externalDir) / "assetforge.log"; }
    fs::path Tool() { return fs::path(GetPlatform().nativeLibDir) / "libassetforge.so"; }
    fs::path GameDir() { return fs::path(GetPlatform().externalDir) / "game"; }

    template <typename F>
    void Update(F&& change)
    {
        std::lock_guard lock(g_prepare.mutex);
        change(g_prepare.status);
    }

    void RemoveCache()
    {
        std::error_code ec;
        for (const char* name : kCacheFiles)
            fs::remove(CacheDir() / name, ec);
        fs::remove(ProgressFile(), ec);
    }

    // UFS shows up as SCSI disks (sda, sdb...), eMMC as mmcblk0 (mmcblk1 is a card slot). Empty when
    // the system does not let the app look.
    std::string StorageKind()
    {
        DIR* dir = opendir("/sys/block");
        if (!dir)
            return {};
        bool scsi = false, mmc = false;
        while (const dirent* entry = readdir(dir))
        {
            const std::string_view name = entry->d_name;
            scsi |= name.size() == 3 && name.starts_with("sd");
            mmc |= name == "mmcblk0";
        }
        closedir(dir);
        return scsi ? "UFS" : mmc ? "eMMC" : "";
    }

    // 64 MB written and synced in internalDir (the cache's storage), in MB/s; 0 if it failed.
    double MeasureWrite()
    {
        const std::string path = (fs::path(GetPlatform().internalDir) / "assetforge.bench").string();
        const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0)
            return 0;
        constexpr size_t kChunk = 4 << 20, kChunks = 16;
        std::vector<uint8_t> chunk(kChunk);
        uint32_t seed = 0x9E3779B9u; // not zeros: a compressing file system would not write them
        for (uint8_t& byte : chunk)
        {
            seed = seed * 1664525u + 1013904223u;
            byte = uint8_t(seed >> 24);
        }
        const auto start = Clock::now();
        bool ok = true;
        for (size_t i = 0; i < kChunks && ok; ++i)
        {
            chunk[0] = uint8_t(i);
            ok = write(fd, chunk.data(), kChunk) == ssize_t(kChunk);
        }
        ok = ok && fdatasync(fd) == 0;
        const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        close(fd);
        unlink(path.c_str());
        return ok && seconds > 0 ? double(kChunk * kChunks) / (1 << 20) / seconds : 0;
    }

    // AssetForge's line: "<phase> <done> <total> <bytes>", or "fin <code>".
    void ReadProgress()
    {
        std::ifstream file(ProgressFile());
        std::string line;
        if (!std::getline(file, line) || line.empty())
            return;
        std::istringstream words(line);
        std::string phase;
        uint64_t done = 0, total = 0, bytes = 0;
        words >> phase >> done >> total >> bytes;
        Update([&](PrepareStatus& s)
        {
            s.phase = phase;
            if (phase == "texturas")
            {
                s.done = done;
                s.total = total;
                s.bytes = bytes;
            }
        });
    }

    void Finish(const char* error, int code = 0)
    {
        Update([&](PrepareStatus& s)
        {
            s.error = error;
            s.code = code;
            s.phase = "fin";
        });
        g_prepare.running = false;
    }

    void Run()
    {
        const auto start = Clock::now();
        // The old cache goes first: its space is counted as free, and a cut-short run never leaves
        // half a cache with assetforge.ok.
        std::error_code ec;
        fs::create_directories(CacheDir(), ec);
        RemoveCache();
        struct statvfs volume {};
        if (statvfs(GetPlatform().internalDir.c_str(), &volume) == 0)
        {
            const uint64_t free = uint64_t(volume.f_bavail) * volume.f_frsize;
            if (free < kNeeded)
            {
                LOGFN_WARNING("launcher: assetforge: {} MB free, {} MB needed", free >> 20, kNeeded >> 20);
                Update([](PrepareStatus& s) { s.needed = kNeeded; });
                Finish("space");
                return;
            }
        }

        const std::string storage = StorageKind();
        const double write = MeasureWrite();
        const bool forced = access((fs::path(GetPlatform().externalDir) / "assetforge_lento").c_str(), F_OK) == 0;
        const bool slow = forced || storage == "eMMC" || (write > 0 && write < kSlowWrite);
        Update([&](PrepareStatus& s)
        {
            s.storage = storage;
            s.writeMBs = write;
            s.slow = slow;
            s.phase = "inicio";
        });
        LOGFN("launcher: assetforge: storage {} writes {:.0f} MB/s{}", storage.empty() ? "unknown" : storage, write,
            slow ? (forced ? " (slow: assetforge_lento)" : " (slow)") : "");
        if (g_prepare.cancel)
        {
            Finish("cancel");
            return;
        }

        const std::string tool = Tool().string();
        if (access(tool.c_str(), X_OK) != 0)
        {
            LOGFN_WARNING("launcher: assetforge: {} cannot run ({})", tool, strerror(errno));
            Finish("tool");
            return;
        }
        // One core stays for the launcher's screen.
        const unsigned threads = std::clamp(std::thread::hardware_concurrency(), 2u, 9u) - 1;
        const std::vector<std::string> args = {tool, "preparar", GameDir().string(), "--texturas", CacheDir().string(),
            "--progreso", ProgressFile().string(), "--hilos", std::to_string(threads), "--tope-mb", "768"};
        std::vector<char*> argv;
        for (const std::string& arg : args)
            argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addopen(&actions, 1, LogFile().c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        posix_spawn_file_actions_adddup2(&actions, 1, 2);
        pid_t pid = -1;
        const int spawned = posix_spawn(&pid, tool.c_str(), &actions, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        if (spawned != 0)
        {
            LOGFN_WARNING("launcher: assetforge: could not start {} ({})", tool, strerror(spawned));
            Finish("start");
            return;
        }
        LOGFN("launcher: assetforge: started (pid {}, {} threads): {} -> {}", pid, threads, GameDir().string(),
            CacheDir().string());

        int status = 0;
        bool stopped = false;
        Clock::time_point stopTime{};
        for (;;)
        {
            const pid_t ended = waitpid(pid, &status, WNOHANG);
            ReadProgress();
            if (ended == pid || (ended < 0 && errno != EINTR))
                break;
            if (g_prepare.cancel && !stopped)
            {
                kill(pid, SIGTERM);
                stopped = true;
                stopTime = Clock::now();
            }
            else if (stopped && Clock::now() - stopTime > std::chrono::seconds(3))
            {
                kill(pid, SIGKILL);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        if (stopped)
        {
            RemoveCache();
            LOGFN("launcher: assetforge: cancelled after {:.0f} s", seconds);
            Finish("cancel");
            return;
        }
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 255;
        std::string mark;
        {
            std::ifstream file(MarkFile());
            std::getline(file, mark);
        }
        if (code == 0 && mark == kMark)
        {
            std::error_code ec;
            fs::remove(ProgressFile(), ec);
            const PrepareStatus s = PrepareStatusGet();
            LOGFN("launcher: assetforge: done in {:.0f} s, {} textures, {} MB", seconds, s.total, s.bytes >> 20);
            Finish("");
            return;
        }
        // The runtime would load what was written whole; without the mark the next Jugar starts over.
        LOGFN_WARNING("launcher: assetforge: ended with code {} after {:.0f} s (mark \"{}\"); see {}", code, seconds, mark,
            LogFile().string());
        Finish(code == 3 ? "write" : "fail", code);
    }
}

bool PrepareNeeded()
{
    if (access(Tool().c_str(), X_OK) != 0)
    {
        LOGFN_WARNING("launcher: assetforge: {} is not in the APK; the game converts its textures as it plays", Tool().string());
        return false;
    }
    std::ifstream file(MarkFile());
    std::string mark;
    std::getline(file, mark);
    return mark != kMark;
}

bool PrepareStart()
{
    if (g_prepare.running.exchange(true))
        return false;
    g_prepare.cancel = false;
    Update([](PrepareStatus& s) { s = PrepareStatus{}; s.phase = "medir"; });
    std::thread(Run).detach();
    return true;
}

PrepareStatus PrepareStatusGet()
{
    PrepareStatus status;
    {
        std::lock_guard lock(g_prepare.mutex);
        status = g_prepare.status;
    }
    status.running = g_prepare.running;
    status.cancelling = g_prepare.cancel;
    return status;
}

void PrepareCancel()
{
    g_prepare.cancel = true;
}
}
#endif
