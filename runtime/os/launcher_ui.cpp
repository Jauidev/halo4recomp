// the launcher's screen (see launcher.h), drawn with Dear ImGui by launcher.cpp. A floating
// grid of liquid-glass tiles over the GPU's background (Mali blue, Adreno red): Jugar and six pages
// (Juego, Partidas, GPU y drivers, Controles, Sistema, Créditos), plus the last crash report.
// One game per APK: the one this library was recompiled from (runtime/game.h, games/<title>/).
// Every tile and card keeps clear of the screen's edges and the camera hole; a tap counts only when
// the finger did not scroll, and the pad moves between tiles (ImGui's gamepad navigation). The
// choices are kept in files/launcher.cfg; Jugar turns them into the game's files/ switches and
// options (Play). The text is written in Spanish, the user's language; Tr shows it in the language
// chosen in Sistema (the phone's by default), from launcher_text.inc, and the game gets the same.
#if defined(__ANDROID__) && defined(XPORT_SHARED)
#include <stdafx.h>
#define IMGUI_DEFINE_MATH_OPERATORS
#include <imgui.h>
#include <imgui_internal.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/api-level.h>
#include <GLES3/gl32.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/system_properties.h>
#endif
#include <ctime>
#include <deque>
#include <unordered_map>
#include "launcher.h"
#include "gpu_probe.h"
#include <game.h>

namespace launcher
{
namespace
{
    namespace fs = std::filesystem;

    enum Font { kSmall, kBody, kTitle, kHuge, kFontCount };
    constexpr float kFontDp[kFontCount] = {14, 18, 23, 38};

    enum class Page { Home, Saves, Gpu, Controls, System, Credits, Crash, Games, Patches, Graphics };
    // Sections hidden from the launcher, their code kept (the user's choice, 2026-12-06): OpenGL ES
    // (GPU y drivers' tab: the game always uses Vulkan) and Parches (Gráficos took its tile).
    constexpr bool kShowGles = false;
    constexpr bool kShowPatches = false;
    enum class Icon
    {
        Play, Graphics, Saves, Gpu, Controls, System, Credits, Back, Chevron, Check, Cross, Lock, Pencil, Bell,
        Warning, Info, Bolt, Gauge, Dot, Sparkle, Console, Trash, Restore, Import, Copy
    };

    using Options = std::vector<const char*>;

    // The launcher's languages and the game's: the phone's language code (Platform::locale) and the
    // Xbox language id for XPORT_LANGUAGE (os/paths.cpp). The order is launcher_text.inc's columns.
    struct Language
    {
        const char* label;
        const char* code;
        int id;
    };
    const Language kLanguages[] = {
        {"Español", "es", 5}, {"English", "en", 1}, {"Français", "fr", 4}, {"Deutsch", "de", 3}, {"Italiano", "it", 6}};
    constexpr int kEnglish = 1;

#include "launcher_text.inc"

    // The Vulkan renderer's requirements (gpu_probe.cpp): label and the text the probe's
    // "missing" list names it by.
    const char* const kRequirements[][2] = {
        {"Vulkan 1.2", "Vulkan 1.2"},
        {"depthClamp", "depthClamp"},
        {"sampleRateShading", "sampleRateShading"},
        {"independentBlend", "independentBlend"},
        {"Descriptor indexing", "descriptor indexing"},
        {"Buffer device address", "bufferDeviceAddress"},
        {"Dynamic rendering", "dynamic rendering"},
    };

    // Everything libgame.so links (build.ninja) and the APK carries. The renderer is LibertyRecomp's
    // (GPL-3, third_party/rexglue/COPYING-LibertyRecomp): credited in every game. GTA IV's Android
    // reference only in its builds (XPORT_TITLE_ID 0x545407F2).
    const char* const kCredits[][2] = {
        {"Liberty Recompiled", "Renderer nativo xnative · GPL-3"},
#if XPORT_TITLE_ID == 0x545407F2
        {"LibertyRecompAndroid", "Referencia · vaduur"},
#endif
        {"ReXGlue SDK", "Runtime de recompilación"},
        {"XenonRecomp", "PowerPC a C++ · hedge-dev"},
        {"XenosRecomp", "Shaders de Xenos · hedge-dev"},
        {"Unleashed Recompiled", "Kernel y XAM · hedge-dev"},
        {"Xenia Canary", "GPU: Vulkan, EDRAM y shaders"},
        {"DirectX Shader Compiler", "Shaders · Microsoft"},
        {"glslang", "Compilador GLSL · Khronos"},
        {"smol-v", "Compresión SPIR-V · Aras Pranckevicius"},
        {"volk", "Carga de Vulkan · Arseny Kapoulkine"},
        {"SMAA", "Antialiasing · Jorge Jimenez"},
        {"Mesa Turnip", "Driver Adreno · builds de KIMCHI y StevenMXZ"},
        {"Mesa PanVK", "Driver Mali · builds de FristOneRR y faux123 (con panvk-kbase-android)"},
        {"Mesa RADV", "Driver Samsung Xclipse · build de JimVulkan"},
        {"libadrenotools", "Carga de drivers · bylaws"},
        {"libGPUCounters", "Contadores de GPU · Arm"},
        {"FFmpeg", "Audio XMA · FFmpeg"},
        {"libmspack", "Descompresión · Stuart Caie"},
        {"Zstandard", "Compresión · Meta"},
        {"Snappy", "Compresión · Google"},
        {"xxHash", "Hash rápido · Yann Collet"},
        {"unordered_dense", "Tablas hash · martinus"},
        {"O(1) Heap", "Memoria · Pavel Kirienko"},
        {"spdlog", "Registro · Gabi Melman"},
        {"fmt", "Formato de texto · Victor Zverovich"},
        {"Dear ImGui", "Interfaz del launcher · Omar Cornut"},
        {"stb_image", "Imágenes · Sean Barrett"},
        {"Khronos · LunarG", "Validation layers y GFXReconstruct"},
    };

    constexpr const char* kTurnipName = "Turnip 27.0.0-R2";
    constexpr int kAutoBackupsKept = 10;

    struct Config
    {
        std::string driver = "auto"; // auto, system, turnip or an imported driver's folder
        int api = 0;                 // Vulkan, OpenGL ES 3.2 (XPORT_GPU_API, rexglue_glue/graphics.cpp)
        int autoBackup = 1;          // Off, Al jugar, Diaria
        std::string lastBackupDay;
        int touch = 0;               // Auto (hidden with a pad), Siempre, Nunca
        int opacity = 2;             // 25, 50, 75, 100 %
        int size = 1;                // Pequeño, Normal, Grande
        int vibration = 0;           // On, Off
        int bgPause = 0;             // On, Off
        int fps = 1;                 // Off, Simple (the rate), Detallado (frame times, CPU, memory, battery)
        int language = 0;            // Automático (the phone's), then kLanguages
        bool welcomeShown = false;   // Importa tu ISO was shown (it shows once)
        // Gráficos: Rendimiento, Calidad (XPORT_GRAPHICS). Halo 4 reads it: the title's throttles
        // each mode sets (TitleGraphicsMode, d3d_hooks.cpp; chosen by the user, 2026-12-06).
        int graphics = 1;
        // FGA (the user's frame generation, libfga.so in the presenter: vulkan_presenter.cpp's
        // FgaPaint): Off, x2 -> XPORT_FGA=1 (x4 removed 2026-12-07: too heavy for the GPU). Its frames
        // show as "FG" in the port's FPS counter (FGA's own counter on the image was removed).
        int fga = 0;
#if XPORT_TITLE_ID == 0x4D530919
        // Halo 4's Gráficos (2026-12-12, the user): Bloom Off, On -> XPORT_BLOOM (off since
        // 2026-12-10: the light burnt the whole map); rexglue_glue/graphics.cpp turns it into the
        // cvar. (A Resolución 540p was taken out the same day: the background drew over the scene,
        // launcher_ui.cpp.con-540p and RESOLUCION_540P.md.)
        int bloom = 0;
#endif
#if XPORT_TITLE_ID == 0x4D5308AB
        // Gears of War 3's Gráficos (games/gears_of_war_3/game.cpp applies them).
        int shadows = 0;             // On, Off: the real-time shadows
        int effects = 0;             // On, Off: the image effects and the particles' full detail
#endif
    };

    struct Notice
    {
        int level; // 0 info, 1 warning, 2 error
        std::string text;
        Page page;
        bool blocks; // Jugar cannot start
    };

    struct ToastItem
    {
        std::string text;
        int level;
        float start;
    };

    struct Save
    {
        std::string folder, episode, mission, date;
        uint64_t bytes = 0;
    };

    struct Backup
    {
        std::string folder, date, kind;
        int saves = 0;
        uint64_t bytes = 0;
    };

    struct Driver
    {
        std::string id, name, dir, library;
        bool usable = true;
        bool bundled = false; // came in the APK (MainActivity.installBundledDrivers): not deletable
        char family = 0;      // 'p' Mesa PanVK (Mali), 't' Mesa Turnip (Adreno), 'r' Mesa RADV
                              // (Samsung Xclipse), 0 not known
        std::string problem;
    };

    // Parches: one installed patch, as MainActivity's Patches.java lists it (internalDir/patches/
    // lista.txt). status: activo, desactivado, reiniciar-on / reiniciar-off (its library changes at
    // the next start), fallo (turned off after failed starts), carga (its library did not load),
    // obsoleto, abi, gpu, api, base (see Patches.java).
    struct PatchItem
    {
        std::string id, status, kinds, name, version, date, description;
        bool official = false; // signed with the port's key
        uint64_t bytes = 0;
    };

    // Comprobar (Sistema): walks the game folder on its own thread.
    struct GameCheck
    {
        std::atomic<bool> running{false};
        std::mutex mutex;
        std::vector<std::string> lines;
    };

    struct Scroller
    {
        bool armed = false, dragging = false, stopped = false;
        float velocity = 0;
        float target = -1, targetStart = 0; // a smooth scroll to this offset (-1: none)
    };

    struct State
    {
        Config config;
        int ui = 0; // the language shown and passed to the game (kLanguages)
        Page page = Page::Home;
        float pageStart = -1, clock = 0, dt = 1 / 60.f, fade = 1;
        float dp = 2.75f;
        float insets[4] = {};
        bool touch = true, adreno = false, playing = false;
        bool xclipse = false; // 2026-12-08: a Samsung Exynos with an Xclipse GPU (UiXclipse)
        Texture background, blurred;
        ImVec2 coverOrigin, coverSize{1, 1};
        ImFont* fonts[kFontCount] = {};
        std::vector<uint8_t> fontData;
        ImDrawList* drawList = nullptr; // set while drawing outside a window (toasts)
        const GpuProbe* gpu = nullptr;
        // The phone's OpenGL ES driver, read from the launcher's own context (UiInit): what the
        // OpenGL ES renderer (third_party/rexglue/src/graphics/gles) would run on.
        struct GlProbe
        {
            bool found = false;
            std::string renderer, vendor, version;
            int major = 0, minor = 0;
            int vertexStorage = 0, fragmentStorage = 0, textureBuffer = 0;
            bool s3tc = false, bufferStorage = false, anisotropic = false;
        } gl;
        int gpuTab = -1; // GPU y drivers: 0 the Vulkan panel, 1 the OpenGL ES one (-1: the API in use)
        bool turnipPresent = false;
        int game = 0; // 0 missing, 1 in game/
        bool xexOk = false; // default.xex is the build this library was recompiled from (XexMatches)
        const char* isoError = nullptr; // Importar ISO refused the file: the overlay's sentence
        float isoErrorStart = 0;
        std::string xex;    // what its header says (the log)
        bool importing = false; // Importar ISO is unpacking a disc (launcher_iso.cpp)
#if XPORT_TITLE_ID == 0x4D530919
        // Jugar is preparing the game (AssetForge, launcher_prepare.cpp): its panel is up, and the
        // game starts when it ends well.
        bool preparing = false;
        float prepareStart = 0;
        float texturesStart = -1;   // when the first textures were counted (the time left starts there)
        uint64_t texturesFirst = 0; // and how many
        float remarkStart = 0;      // the remark shown under the bar, and since when
        size_t remark = 0;
        bool prepareSkipped = false; // it ended badly or was cancelled: Jugar plays without it
#endif
        std::vector<Save> saves;
        std::vector<Backup> backups;
        std::vector<Driver> drivers;
        std::vector<PatchItem> patches;
        std::vector<std::pair<std::string, std::string>> patchNotices; // reason (fallo, carga), name
        std::string runningPatch;   // the patch whose library runs, empty for the APK's
        bool patchRestart = false;  // a library change waits for the next start
        bool patchBusy = false;     // Importar parche or an action is running in MainActivity
        std::vector<Notice> notices;
        bool noticesOpen = false;
        bool welcome = false; // the launcher opened without the game: Importa tu ISO over the home
        std::deque<ToastItem> toasts;
        std::string gamepad;
        std::string confirm;
        float confirmTime = 0;
        float backTime = -10;
        Scroller scroll;
        float viewHeight = 0;
        bool resetScroll = false;
        std::string crash, crashDate;
        GameCheck check;
    };
    State g;

    // ---------- language ----------

    // The text in the language shown: a Spanish text launcher_text.inc has, translated; any other
    // (names, numbers, text already translated) as it is.
    std::string_view Tr(std::string_view text)
    {
        if (g.ui <= 0 || g.ui >= int(std::size(kLanguages)) || text.size() > 512)
            return text;
        static const auto table = []
        {
            std::unordered_map<std::string_view, const char* const*> map;
            for (const auto& row : kTranslations)
                map.emplace(row[0], row);
            return map;
        }();
        const auto it = table.find(text);
        return it == table.end() ? text : std::string_view(it->second[g.ui]);
    }

    // A Spanish format string translated, then formatted.
    template <typename... Args>
    std::string Trf(std::string_view format, const Args&... args)
    {
        return fmt::vformat(Tr(format), fmt::make_format_args(args...));
    }

    // A number with the language's decimal mark (a dot in English, a comma in the others).
    std::string Decimal(double value, int digits)
    {
        std::string text = fmt::format("{:.{}f}", value, digits);
        if (g.ui != kEnglish)
            std::replace(text.begin(), text.end(), '.', ',');
        return text;
    }

    // Automático takes the phone's language, English when the game has no text in it.
    int LanguageIndex(int choice)
    {
        if (choice > 0 && choice <= int(std::size(kLanguages)))
            return choice - 1;
        const std::string& locale = GetPlatform().locale;
        for (int i = 0; i < int(std::size(kLanguages)); ++i)
        {
            if (locale.rfind(kLanguages[i].code, 0) == 0)
                return i;
        }
        return kEnglish;
    }

    // ---------- files ----------

    // One game per APK, in the app's external files folder.
    constexpr int kThisGame = 1;

    fs::path External() { return GetPlatform().externalDir; }
    fs::path SaveDir() { return External() / "save"; }
    fs::path BackupDir() { return External() / "backups"; }
    fs::path GameDir() { return External() / "game"; }
    fs::path DriverDir() { return fs::path(GetPlatform().internalDir) / "drivers"; }
    fs::path PatchDir() { return fs::path(GetPlatform().internalDir) / "patches"; }

    std::string ReadText(const fs::path& path, size_t limit = 1 << 20)
    {
        std::string text;
        if (FILE* file = fopen(path.c_str(), "rb"))
        {
            text.resize(limit);
            text.resize(fread(text.data(), 1, limit, file));
            fclose(file);
        }
        return text;
    }

    bool WriteText(const fs::path& path, const std::string& text)
    {
        FILE* file = fopen(path.c_str(), "wb");
        if (!file)
            return false;
        const bool ok = fwrite(text.data(), 1, text.size(), file) == text.size();
        return fclose(file) == 0 && ok;
    }

    uint64_t TreeSize(const fs::path& path)
    {
        std::error_code ec;
        if (fs::is_regular_file(path, ec))
            return fs::file_size(path, ec);
        uint64_t bytes = 0;
        for (auto it = fs::recursive_directory_iterator(path, ec); !ec && it != fs::recursive_directory_iterator();
             it.increment(ec))
        {
            if (it->is_regular_file(ec))
                bytes += it->file_size(ec);
        }
        return bytes;
    }

    std::string Size(uint64_t bytes)
    {
        if (bytes < 1024 * 1024)
            return fmt::format("{} KB", (bytes + 1023) / 1024);
        return Decimal(bytes / (1024.0 * 1024.0), 1) + " MB";
    }

    std::string Now(const char* format)
    {
        const time_t now = time(nullptr);
        tm local{};
        localtime_r(&now, &local);
        char text[64];
        strftime(text, sizeof(text), format, &local);
        return text;
    }

    // The value of "key": "..." in a meta.json (drivers); empty without one.
    std::string JsonString(const std::string& json, const char* key)
    {
        size_t at = json.find(std::string("\"") + key + "\"");
        if (at == std::string::npos)
            return {};
        at = json.find(':', at);
        at = at == std::string::npos ? at : json.find('"', at);
        if (at == std::string::npos)
            return {};
        std::string value;
        for (size_t i = at + 1; i < json.size() && json[i] != '"'; ++i)
            value += json[i] == '\\' && i + 1 < json.size() ? json[++i] : json[i];
        return value;
    }

    // A save is a folder in save/ and its <folder>.xcontent record; cache/ and hdd/ are not saves.
    bool IsSaveFolder(const fs::directory_entry& entry)
    {
        std::error_code ec;
        const std::string name = entry.path().filename().string();
        return entry.is_directory(ec) && !name.empty() && name[0] != '.' && name != "cache" && name != "hdd";
    }

    // The save's display name (XCONTENT_DATA::szDisplayName, UTF-16 big-endian at offset 8):
    // "<episode> - <mission> - MM/DD/YY HH:MM:SS" in some games, any name in the others.
    void ReadSaveName(Save& save, const fs::path& record)
    {
        const std::string data = ReadText(record, 8 + 256);
        std::string name;
        for (size_t i = 8; i + 1 < data.size(); i += 2)
        {
            const uint32_t c = uint32_t(uint8_t(data[i])) << 8 | uint8_t(data[i + 1]);
            if (c == 0)
                break;
            if (c < 0x80)
                name += char(c);
            else if (c < 0x800)
                name += {char(0xC0 | c >> 6), char(0x80 | (c & 0x3F))};
            else
                name += {char(0xE0 | c >> 12), char(0x80 | (c >> 6 & 0x3F)), char(0x80 | (c & 0x3F))};
        }
        const size_t first = name.find(" - "), last = name.rfind(" - ");
        if (first == std::string::npos || last == first)
        {
            save.mission = name.empty() ? save.folder : name;
            return;
        }
        save.episode = name.substr(0, first);
        save.mission = name.substr(first + 3, last - first - 3);
        int month, day, year, hour, minute;
        if (sscanf(name.c_str() + last + 3, "%d/%d/%d %d:%d", &month, &day, &year, &hour, &minute) == 5)
            save.date = fmt::format("{:02}/{:02}/{} {:02}:{:02}", day, month, 2000 + year % 100, hour, minute);
    }

    void ScanSaves()
    {
        g.saves.clear();
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(SaveDir(), ec))
        {
            if (!IsSaveFolder(entry))
                continue;
            Save save;
            save.folder = entry.path().filename().string();
            fs::path record = entry.path();
            record += ".xcontent";
            ReadSaveName(save, record);
            save.bytes = TreeSize(entry.path()) + TreeSize(record);
            g.saves.push_back(std::move(save));
        }
        std::sort(g.saves.begin(), g.saves.end(), [](const Save& a, const Save& b) { return a.folder < b.folder; });
    }

    void ScanBackups()
    {
        g.backups.clear();
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(BackupDir(), ec))
        {
            if (!entry.is_directory(ec))
                continue;
            Backup backup;
            backup.folder = entry.path().filename().string();
            int year, month, day, hour, minute, second;
            if (sscanf(backup.folder.c_str(), "%d-%d-%d_%d-%d-%d", &year, &month, &day, &hour, &minute, &second) != 6)
                continue;
            backup.date = fmt::format("{:02}/{:02}/{} {:02}:{:02}", day, month, year, hour, minute);
            backup.kind = backup.folder.ends_with("_auto") ? "Automática"
                : backup.folder.ends_with("_antes") ? "Antes de restaurar o borrar" : "Manual";
            for (const auto& item : fs::directory_iterator(entry.path(), ec))
                backup.saves += IsSaveFolder(item);
            backup.bytes = TreeSize(entry.path());
            g.backups.push_back(std::move(backup));
        }
        std::sort(g.backups.begin(), g.backups.end(), [](const Backup& a, const Backup& b) { return a.folder > b.folder; });
    }

    // What an imported driver is, from the names of its debug variables in the library: 'p' Mesa
    // PanVK (Mali), 't' Mesa Turnip (Adreno), 'r' Mesa RADV (Samsung Xclipse, 2026-12-08), 0
    // something else. Its file name doesn't say: GameHub's PanVK package calls it
    // libvulkan_freedreno.so, and an RADV package for Bannerlator libvulkan_freedreno_radv.so.
    char DriverFamily(const std::string& path)
    {
        char family = 0;
#ifdef __ANDROID__
        const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return 0;
        struct stat info{};
        if (fstat(fd, &info) == 0 && info.st_size > 0)
        {
            const size_t size = size_t(info.st_size);
            void* data = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (data != MAP_FAILED)
            {
                const auto has = [&](const char* text) { return memmem(data, size, text, strlen(text)) != nullptr; };
                family = has("PANVK_DEBUG") ? 'p' : has("TU_DEBUG") ? 't' : has("RADV_DEBUG") ? 'r' : 0;
                munmap(data, size);
            }
        }
        close(fd);
#endif
        return family;
    }

    void ScanDrivers()
    {
        g.drivers.clear();
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(DriverDir(), ec))
        {
            // .import and .bundled-<id>: a driver MainActivity is still unpacking.
            if (const std::string folder = entry.path().filename().string(); folder.empty() || folder[0] == '.')
                continue;
            const std::string meta = ReadText(entry.path() / "meta.json", 64 * 1024);
            if (meta.empty())
                continue;
            Driver driver;
            driver.id = entry.path().filename().string();
            driver.dir = entry.path().string() + "/";
            driver.library = JsonString(meta, "libraryName");
            driver.name = JsonString(meta, "name");
            if (driver.name.empty())
                driver.name = driver.id;
            const std::string version = JsonString(meta, "driverVersion");
            int major = 0, minor = 0;
            const size_t digits = version.find_first_of("0123456789");
            if (digits != std::string::npos)
                sscanf(version.c_str() + digits, "%d.%d", &major, &minor);
            driver.bundled = access((driver.dir + ".bundled").c_str(), F_OK) == 0;
            // "minApi": 36 (a number): the Android version the driver's libraries were built for.
            [[maybe_unused]] int minApi = 0;
            if (const size_t key = meta.find("\"minApi\""); key != std::string::npos)
            {
                if (const size_t colon = meta.find(':', key); colon != std::string::npos)
                    minApi = atoi(meta.c_str() + colon + 1);
            }
            if (driver.library.empty() || access((driver.dir + driver.library).c_str(), R_OK) != 0)
                driver.problem = Tr("Falta la librería del driver");
#ifdef __ANDROID__
            else if (minApi > android_get_device_api_level())
                driver.problem = Trf("Necesita Android con API {} (este tiene {})", minApi, android_get_device_api_level());
#endif
            else if (major == 1 && minor < 2)
                driver.problem = Trf("Vulkan {}.{}: necesita 1.2", major, minor);
            if (driver.problem.empty())
            {
                // Each runs only on its own GPU's kernel driver (KGSL, Mali's kbase or Samsung's
                // sgpu for the Xclipse).
                driver.family = DriverFamily(driver.dir + driver.library);
                const char wanted = g.adreno ? 't' : g.xclipse ? 'r' : 'p';
                if (driver.family == 'p' && wanted != 'p')
                    driver.problem = Tr("Es un driver PanVK, para Mali");
                else if (driver.family == 't' && wanted != 't')
                    driver.problem = Tr("Es un driver Turnip, para Adreno");
                else if (driver.family == 'r' && wanted != 'r')
                    driver.problem = Tr("Es un driver RADV, para Samsung Xclipse");
            }
            driver.usable = driver.problem.empty();
            if (!driver.usable)
                LOGFN_WARNING("launcher: driver {} not usable: {}", driver.id, driver.problem);
            g.drivers.push_back(std::move(driver));
        }
    }

    // Patches.java's lista.txt (tab-separated): "#" what runs and whether a restart is needed, "!"
    // a patch turned off at this start, then one line per patch, newest first.
    void ScanPatches()
    {
        g.patches.clear();
        g.patchNotices.clear();
        g.runningPatch.clear();
        g.patchRestart = false;
        const std::string text = ReadText(PatchDir() / "lista.txt", 256 * 1024);
        size_t start = 0;
        while (start < text.size())
        {
            size_t end = text.find('\n', start);
            if (end == std::string::npos)
                end = text.size();
            std::vector<std::string> fields;
            for (size_t at = start; at <= end;)
            {
                size_t tab = text.find('\t', at);
                if (tab == std::string::npos || tab > end)
                    tab = end;
                fields.push_back(text.substr(at, tab - at));
                at = tab + 1;
            }
            start = end + 1;
            if (fields.empty() || fields[0].empty())
                continue;
            if (fields[0] == "#" && fields.size() >= 5)
            {
                g.runningPatch = fields[3] == "-" ? std::string() : fields[3];
                g.patchRestart = fields[4] == "1";
            }
            else if (fields[0] == "!" && fields.size() >= 3)
            {
                g.patchNotices.emplace_back(fields[1], fields[2]);
            }
            else if (fields.size() >= 9)
            {
                PatchItem patch;
                patch.id = fields[0];
                patch.status = fields[1];
                patch.official = fields[2] == "1";
                patch.kinds = fields[3];
                patch.name = fields[4];
                patch.version = fields[5];
                patch.bytes = strtoull(fields[6].c_str(), nullptr, 10);
                patch.date = fields[7];
                patch.description = fields[8];
                g.patches.push_back(std::move(patch));
            }
        }
    }

    // The library was recompiled from one default.xex: another executable does not match the
    // recompiled code and crashes, so its header (plain, in front of the encrypted image) is checked:
    // the execution info record has the title, media ID and version the port was made from
    // (games/<title>/game.cmake; a media or version of 0 accepts any).
    // data: the file's first bytes (256 KB hold the header). 1 the port's game, 0 another, -1 the
    // game but not the disc this port was recompiled from.
    int XexHeadGame(const std::string& data, std::string& found)
    {
        const auto u32 = [&](size_t at)
        {
            return at + 4 <= data.size() ? uint32_t(uint8_t(data[at])) << 24 | uint32_t(uint8_t(data[at + 1])) << 16 |
                    uint32_t(uint8_t(data[at + 2])) << 8 | uint8_t(data[at + 3])
                                         : 0u;
        };
        if (data.size() < 0x18 || data.compare(0, 4, "XEX2") != 0)
        {
            found = "not a XEX2";
            return 0;
        }
        for (uint32_t i = 0, count = u32(0x14); i < count && 0x20 + i * 8 <= data.size(); ++i)
        {
            if (u32(0x18 + i * 8) != 0x00040006) // XEX_HEADER_EXECUTION_INFO
                continue;
            const uint32_t at = u32(0x1C + i * 8);
            const uint32_t media = u32(at), version = u32(at + 4), title = u32(at + 12);
            found = fmt::format("title {:08X} media {:08X} version {:08X}", title, media, version);
            if (title != uint32_t(XPORT_TITLE_ID))
                return 0;
            // A game has the same title ID in every region, so another disc of it gets here.
            const bool mediaOk = uint32_t(XPORT_XEX_MEDIA) == 0 || media == uint32_t(XPORT_XEX_MEDIA);
            const bool versionOk = uint32_t(XPORT_XEX_VERSION) == 0 || version == uint32_t(XPORT_XEX_VERSION);
            return mediaOk && versionOk ? 1 : -1;
        }
        found = "no execution info";
        return 0;
    }

    bool XexMatches(const fs::path& path, int game, std::string& found)
    {
        return XexHeadGame(ReadText(path, 256 * 1024), found) == game;
    }

    void ScanGame()
    {
        std::error_code ec;
        g.game = fs::is_regular_file(GameDir() / "default.xex", ec) ? kThisGame : 0;
        g.xex.clear();
        g.xexOk = g.game != 0 && XexMatches(GameDir() / "default.xex", kThisGame, g.xex);
    }

    const char* GameLabel()
    {
        return g.game == 0 ? Tr("Juego no encontrado").data() : game::Title();
    }

    // ---------- settings ----------

    fs::path ConfigPath() { return External() / "launcher.cfg"; }

    void SaveConfig()
    {
        const Config& c = g.config;
        std::string text = fmt::format("driver={}\nauto_backup={}\nlast_backup={}\ntouch={}\nopacity={}\n"
                            "size={}\nvibration={}\nbg_pause={}\nfps={}\nlang={}\nwelcome_shown={}\n",
            c.driver, c.autoBackup, c.lastBackupDay, c.touch, c.opacity, c.size, c.vibration,
            c.bgPause, c.fps, c.language == 0 ? "auto" : kLanguages[c.language - 1].code, int(c.welcomeShown));
#if XPORT_TITLE_ID == 0x4D5308AB
        text += fmt::format("shadows={}\neffects={}\n", c.shadows, c.effects);
#endif
        text += fmt::format("api={}\ngraphics={}\nfga={}\n", c.api, c.graphics, c.fga);
#if XPORT_TITLE_ID == 0x4D530919
        text += fmt::format("bloom={}\n", c.bloom);
#endif
        if (!WriteText(ConfigPath(), text))
            LOGFN_WARNING("launcher: {} could not be written", ConfigPath().string());
    }

    void LoadConfig()
    {
        Config& c = g.config;
        const std::string text = ReadText(ConfigPath(), 16 * 1024);
        bool lang = false;
        size_t start = 0;
        while (start < text.size())
        {
            size_t end = text.find('\n', start);
            if (end == std::string::npos)
                end = text.size();
            const std::string line = text.substr(start, end - start);
            start = end + 1;
            const size_t equals = line.find('=');
            if (equals == std::string::npos)
                continue;
            const std::string key = line.substr(0, equals), value = line.substr(equals + 1);
            auto number = [&](int& field, int count)
            {
                const int parsed = atoi(value.c_str());
                if (parsed >= 0 && parsed < count)
                    field = parsed;
            };
            if (key == "driver") c.driver = value.empty() ? "auto" : value;
            else if (key == "api") number(c.api, 2);
            else if (key == "graphics") number(c.graphics, 2);
#if XPORT_TITLE_ID == 0x4D530919
            else if (key == "bloom") number(c.bloom, 2);
#endif
            else if (key == "fga") { number(c.fga, 3); if (c.fga > 1) c.fga = 1; }  // the old x4: x2
            else if (key == "auto_backup") number(c.autoBackup, 3);
            else if (key == "last_backup") c.lastBackupDay = value;
            else if (key == "touch") number(c.touch, 3);
            else if (key == "opacity") number(c.opacity, 4);
            else if (key == "size") number(c.size, 3);
            else if (key == "vibration") number(c.vibration, 2);
            else if (key == "bg_pause") number(c.bgPause, 2);
            else if (key == "fps") number(c.fps, 3);
            else if (key == "welcome_shown") c.welcomeShown = value == "1";
#if XPORT_TITLE_ID == 0x4D5308AB
            else if (key == "shadows") number(c.shadows, 2);
            else if (key == "effects") number(c.effects, 2);
#endif
            else if (key == "lang")
            {
                lang = true;
                c.language = 0;
                for (int i = 0; i < int(std::size(kLanguages)); ++i)
                {
                    if (value == kLanguages[i].code)
                        c.language = i + 1;
                }
            }
            // Before 0.8.0D: an index into kLanguages, Español (0) the default and no Automático.
            else if (key == "language" && !lang)
            {
                const int old = atoi(value.c_str());
                c.language = old > 0 && old < int(std::size(kLanguages)) ? old + 1 : 0;
            }
        }
        // OpenGL ES hidden: the game uses Vulkan.
        if (!kShowGles)
            c.api = 0;
    }

    // ---------- GPU and drivers ----------

    bool SystemDriverOk() { return g.gpu && g.gpu->found && g.gpu->missing.empty(); }

    // The OpenGL ES renderer's heap (gles_renderer.cpp: 256 bytes, 32 MiB of regions, 3 x 16 MiB) in
    // RGBA32UI texels: what a texture buffer must hold for vertex shaders without storage buffers.
    constexpr int kGlesHeapTexels = int((256u + (32u << 20) + 3u * (16u << 20)) / 16u);

    bool GlesVersionOk() { return g.gl.found && (g.gl.major > 3 || (g.gl.major == 3 && g.gl.minor >= 2)); }
    bool GlesVertexMemoryOk() { return g.gl.vertexStorage > 0 || g.gl.textureBuffer >= kGlesHeapTexels; }
    bool GlesOk() { return GlesVersionOk() && g.gl.fragmentStorage > 0 && GlesVertexMemoryOk(); }

    // UiInit, with the launcher's OpenGL ES 3 context current (EGL gives the newest 3.x the driver has).
    void ProbeGl()
    {
        auto& p = g.gl;
        const auto text = [](GLenum name)
        {
            const char* value = reinterpret_cast<const char*>(glGetString(name));
            return std::string(value ? value : "");
        };
        p.renderer = text(GL_RENDERER);
        p.vendor = text(GL_VENDOR);
        p.version = text(GL_VERSION);
        p.found = !p.renderer.empty() && !p.version.empty();
        if (!p.found)
            return;
        glGetIntegerv(GL_MAJOR_VERSION, &p.major);
        glGetIntegerv(GL_MINOR_VERSION, &p.minor);
        if (p.major > 3 || (p.major == 3 && p.minor >= 1))
        {
            glGetIntegerv(GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS, &p.vertexStorage);
            glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &p.fragmentStorage);
        }
        if (GlesVersionOk())
            glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &p.textureBuffer);
        GLint extensions = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &extensions);
        for (GLint i = 0; i < extensions; ++i)
        {
            const char* name = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, GLuint(i)));
            if (!name)
                continue;
            const std::string_view extension(name);
            p.s3tc |= extension == "GL_EXT_texture_compression_s3tc";
            p.bufferStorage |= extension == "GL_EXT_buffer_storage";
            p.anisotropic |= extension == "GL_EXT_texture_filter_anisotropic";
        }
        while (glGetError() != GL_NO_ERROR)
        {
        }
        LOGFN("gpu: {} ({}), {}: vertex storage {}, fragment storage {}, texture buffer {}, S3TC {}: OpenGL ES renderer {}",
            p.renderer, p.vendor, p.version, p.vertexStorage, p.fragmentStorage, p.textureBuffer, p.s3tc,
            GlesOk() ? "OK" : "not supported");
    }

    // "OpenGL ES 3.2 v1.r44p1-01eac0..." -> "3.2" and the driver's own part.
    std::string GlesVersionNumber() { return fmt::format("{}.{}", g.gl.major, g.gl.minor); }
    std::string GlesDriverText()
    {
        const std::string& version = g.gl.version;
        size_t at = version.rfind("OpenGL ES ", 0) == 0 ? version.find(' ', 10) : std::string::npos;
        return at == std::string::npos ? version : version.substr(at + 1);
    }

    const Driver* ImportedDriver(const std::string& id)
    {
        for (const Driver& driver : g.drivers)
        {
            if (driver.id == id)
                return &driver;
        }
        return nullptr;
    }

    // The driver the game will load: "system", "turnip" or an imported driver's id.
    std::string ActiveDriver()
    {
        if (!g.adreno)
        {
            // Mali: the phone's driver, or an imported one (Mesa PanVK) when it was chosen.
            if (const Driver* driver = ImportedDriver(g.config.driver); driver && driver->usable)
                return g.config.driver;
            // 2026-12-08, Samsung Xclipse: the bundled Mesa RADV when the phone's driver cannot run
            // the renderer (as Turnip on an Adreno), unless the phone's driver was chosen.
            if (g.xclipse && g.config.driver != "system" && !SystemDriverOk())
            {
                for (const Driver& driver : g.drivers)
                {
                    if (driver.usable && driver.family == 'r')
                        return driver.id;
                }
            }
            return "system";
        }
        const std::string& chosen = g.config.driver;
        if (chosen == "system" && SystemDriverOk())
            return chosen;
        if (chosen == "turnip" && g.turnipPresent)
            return chosen;
        if (const Driver* driver = ImportedDriver(chosen); driver && driver->usable)
            return chosen;
        return SystemDriverOk() || !g.turnipPresent ? "system" : "turnip";
    }

    std::string DriverName(const std::string& id)
    {
        if (id == "system")
            return std::string(Tr("Driver del sistema"));
        if (id == "turnip")
            return kTurnipName;
        const Driver* driver = ImportedDriver(id);
        return driver ? driver->name : id;
    }

    std::string GpuName()
    {
        if (!g.gpu || !g.gpu->found)
            return std::string(Tr("GPU sin Vulkan"));
        std::string name = g.gpu->device;
        for (const char* noise : {" (TM)", "(TM)"})
        {
            if (const size_t at = name.find(noise); at != std::string::npos)
                name.erase(at, strlen(noise));
        }
        return name;
    }

    // ---------- notices ----------

    void Toast(const std::string& text, int level = 0)
    {
        g.toasts.push_back({text, level, g.clock});
        while (g.toasts.size() > 3)
            g.toasts.pop_front();
    }

    void BuildNotices()
    {
        g.notices.clear();
        if (g.game == 0)
            g.notices.push_back({2, std::string(Tr("No se encuentra el juego: toca para importar la ISO")), Page::Games, true});
        if (g.game == kThisGame && !g.xexOk)
            g.notices.push_back({2, std::string(Tr("Versión del juego no compatible: usa el disco con el que se hizo el port, sin actualizaciones")),
                Page::Games, true});
        // OpenGL ES 3.2 chosen: the Vulkan driver's requirements do not apply (the game falls back
        // to Vulkan by itself only if the phone has no OpenGL ES 3.2).
        if (g.config.api == 1 && !GlesOk())
            g.notices.push_back({1, std::string(Tr("Tu GPU no admite el renderer OpenGL ES: el juego usará Vulkan")), Page::Gpu, false});
        else if (g.config.api == 1 && g.gl.vertexStorage < 1)
            g.notices.push_back({0, std::string(Tr("Se usará OpenGL ES 3.2 (experimental, sin partículas de GPU en esta GPU)")), Page::Gpu, false});
        else if (g.config.api == 1)
            g.notices.push_back({0, std::string(Tr("Se usará OpenGL ES 3.2 (experimental)")), Page::Gpu, false});
        else if (!g.gpu || !g.gpu->found)
        {
            g.notices.push_back({2, std::string(Tr("No se encontró una GPU con Vulkan")) +
                (g.gpu && !g.gpu->missing.empty() ? " (" + g.gpu->missing + ")" : std::string()), Page::Gpu,
                !g.adreno && ActiveDriver() == "system"});
        }
        else if (!g.gpu->missing.empty())
        {
            // Mali with an imported driver (PanVK): the renderer checks that one when the game starts.
            if (!g.adreno && ActiveDriver() == "system")
                g.notices.push_back({2, Trf("Tu GPU no es compatible con el renderer: {}", g.gpu->missing), Page::Gpu, true});
            else if (!g.adreno)
                g.notices.push_back({0, Trf("Se usará {}: el driver del sistema no es compatible", DriverName(ActiveDriver())), Page::Gpu, false});
            else if (!g.turnipPresent)
                g.notices.push_back({2, std::string(Tr("El driver del sistema no es compatible y falta Turnip en la APK")), Page::Gpu, true});
            else if (ActiveDriver() == "turnip")
                g.notices.push_back({0, std::string(Tr("Se usará Turnip: el driver del sistema no es compatible")), Page::Gpu, false});
        }
        if (g.config.api == 0 && g.config.driver != "auto" && ActiveDriver() != g.config.driver)
            g.notices.push_back({1, Trf("El driver elegido no está disponible: se usará {}", DriverName(ActiveDriver())), Page::Gpu, false});
        for (const auto& [reason, name] : g.patchNotices)
        {
            if (!kShowPatches)
                break;
            g.notices.push_back({1, reason == "fallo" ? Trf("Parche desactivado: {} cerraba el juego al arrancar", name)
                                                      : Trf("Parche desactivado: {} no se pudo cargar", name),
                Page::Patches, false});
        }
        if (kShowPatches && g.patchRestart)
            g.notices.push_back({0, std::string(Tr("Reinicia para aplicar los cambios de los parches")), Page::Patches, false});
        std::error_code ec;
        if (fs::is_regular_file(External() / "crash.txt", ec))
            g.notices.push_back({1, std::string(Tr("La última partida se cerró por un error: toca para ver el informe")), Page::Crash, false});
        const Platform& platform = GetPlatform();
        if (platform.availMem && platform.availMem < 1536ull * 1024 * 1024)
        {
            g.notices.push_back({1, Trf("Poca memoria libre ({} GB): cierra otras apps antes de jugar",
                Decimal(platform.availMem / (1024.0 * 1024 * 1024), 1)), Page::System, false});
        }
    }

    const Notice* Blocking()
    {
        for (const Notice& notice : g.notices)
        {
            if (notice.blocks)
                return &notice;
        }
        return nullptr;
    }

    int WorstNotice()
    {
        int level = -1;
        for (const Notice& notice : g.notices)
            level = std::max(level, notice.level);
        return level;
    }

    // After the language setting changed: the texts made in advance are made again.
    void ApplyLanguage()
    {
        g.ui = LanguageIndex(g.config.language);
        ScanDrivers();
        BuildNotices();
    }

    // ---------- backups ----------

    // The map caches the game copies from the disc into its cache partitions (cache000.map ...
    // in save/cache0 and save/cache1, 1.4-3 GB): it makes them again when they are missing.
    // Halo 4's real saves there (savegames, autosave, preferences.dat) are about 23 MB.
    bool IsRegenerableCache(const fs::path& file)
    {
        const std::string name = file.filename().string();
        if (name.size() < 10 || name.compare(0, 5, "cache") != 0 || !name.ends_with(".map"))
            return false;
        for (size_t i = 5; i + 4 < name.size(); ++i)
            if (name[i] < '0' || name[i] > '9')
                return false;
        return true;
    }

    // A save folder copied without its map caches (2026-11-27: each automatic copy took 3.1 GB,
    // ten of them 31 GB of the phone).
    bool CopySaveFolder(const fs::path& source, const fs::path& target)
    {
        std::error_code ec;
        fs::create_directories(target, ec);
        if (ec)
            return false;
        for (auto it = fs::recursive_directory_iterator(source, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        {
            const fs::path relative = fs::relative(it->path(), source, ec);
            if (ec)
                return false;
            if (it->is_directory(ec))
            {
                fs::create_directories(target / relative, ec);
            }
            else if (!IsRegenerableCache(it->path()))
            {
                fs::copy_file(it->path(), target / relative, fs::copy_options::overwrite_existing, ec);
            }
            if (ec)
                return false;
        }
        return !ec;
    }

    // Copies every save (folder and record) into backups/<date>[_<kind>]/; returns false with
    // nothing to copy or on a copy error (the half-made copy is removed).
    bool MakeBackup(const char* kind)
    {
        std::error_code ec;
        const std::string name = Now("%Y-%m-%d_%H-%M-%S") + (kind ? std::string("_") + kind : std::string());
        const fs::path target = BackupDir() / name;
        int copied = 0;
        bool ok = true;
        for (const auto& entry : fs::directory_iterator(SaveDir(), ec))
        {
            if (!IsSaveFolder(entry))
                continue;
            if (copied == 0)
                fs::create_directories(target, ec);
            ok = CopySaveFolder(entry.path(), target / entry.path().filename()) && ok;
            fs::path record = entry.path();
            record += ".xcontent";
            if (fs::exists(record, ec))
            {
                fs::copy_file(record, target / record.filename(), fs::copy_options::overwrite_existing, ec);
                ok = ok && !ec;
            }
            ++copied;
        }
        if (copied && !ok)
        {
            fs::remove_all(target, ec);
            LOGFN_WARNING("launcher: backup {} failed", name);
        }
        else if (copied)
        {
            LOGFN("launcher: backup {} ({} saves)", name, copied);
        }
        // Only the newest automatic copies are kept; the manual ones stay until deleted.
        if (kind)
        {
            ScanBackups();
            int automatic = 0;
            for (const Backup& backup : g.backups)
            {
                if (backup.kind != "Manual" && ++automatic > kAutoBackupsKept)
                    fs::remove_all(BackupDir() / backup.folder, ec);
            }
        }
        ScanBackups();
        return copied && ok;
    }

    void RemoveSaves()
    {
        std::error_code ec;
        std::vector<fs::path> doomed;
        for (const auto& entry : fs::directory_iterator(SaveDir(), ec))
        {
            if (IsSaveFolder(entry))
            {
                doomed.push_back(entry.path());
                fs::path record = entry.path();
                record += ".xcontent";
                doomed.push_back(record);
            }
        }
        for (const fs::path& path : doomed)
            fs::remove_all(path, ec);
    }

    void RestoreBackup(const Backup& backup)
    {
        std::error_code ec;
        const fs::path source = BackupDir() / backup.folder;
        if (!fs::is_directory(source, ec))
        {
            Toast("La copia ya no existe", 2);
            return;
        }
        if (!g.saves.empty() && !MakeBackup("antes"))
        {
            Toast("No se pudo hacer una copia de las partidas actuales: no se ha restaurado nada", 2);
            return;
        }
        // Copies leave the map caches out (CopySaveFolder): keep the current ones across the
        // restore, moved aside (a '.' folder RemoveSaves skips) and back where the copy has none.
        const fs::path kept = SaveDir() / ".restore_caches";
        fs::remove_all(kept, ec);
        std::vector<fs::path> kept_files;
        for (const auto& folder : fs::directory_iterator(SaveDir(), ec))
        {
            if (!IsSaveFolder(folder))
                continue;
            for (auto it = fs::recursive_directory_iterator(folder.path(), ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
            {
                if (it->is_directory(ec) || !IsRegenerableCache(it->path()))
                    continue;
                const fs::path relative = fs::relative(it->path(), SaveDir(), ec);
                std::error_code move_ec;
                fs::create_directories((kept / relative).parent_path(), move_ec);
                fs::rename(it->path(), kept / relative, move_ec);
                if (!move_ec)
                    kept_files.push_back(relative);
            }
            ec.clear();
        }
        RemoveSaves();
        fs::create_directories(SaveDir(), ec);
        bool ok = true;
        for (const auto& entry : fs::directory_iterator(source, ec))
        {
            fs::copy(entry.path(), SaveDir() / entry.path().filename(),
                fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
            ok = ok && !ec;
        }
        for (const fs::path& relative : kept_files)
        {
            std::error_code move_ec;
            if (fs::exists(SaveDir() / relative, move_ec))
                continue;
            fs::create_directories((SaveDir() / relative).parent_path(), move_ec);
            fs::rename(kept / relative, SaveDir() / relative, move_ec);
        }
        fs::remove_all(kept, ec);
        ScanSaves();
        ScanBackups();
        Toast(ok ? Trf("Copia del {} restaurada", backup.date) : std::string(Tr("La copia se restauró con errores")), ok ? 0 : 2);
        LOGFN("launcher: restored {}{}", backup.folder, ok ? "" : " with errors");
    }

    void DeleteSave(const Save& save)
    {
        if (!MakeBackup("antes"))
        {
            Toast("No se pudo hacer la copia de seguridad: la partida no se ha borrado", 2);
            return;
        }
        std::error_code ec;
        fs::remove_all(SaveDir() / save.folder, ec);
        fs::remove(SaveDir() / (save.folder + ".xcontent"), ec);
        const std::string name = save.mission;
        ScanSaves();
        Toast(Trf("Partida borrada (hay una copia en Copias de seguridad): {}", name));
    }

    // ---------- the game check ----------

    void StartGameCheck()
    {
        if (g.check.running.exchange(true))
            return;
        {
            std::lock_guard lock(g.check.mutex);
            g.check.lines = {" Comprobando…"};
        }
        // Each line starts with '+' (found), '-' (missing) or ' ' (information).
        const std::string totals(Tr(" {} archivos · {} GB"));
        const std::string version = std::string(g.xexOk ? "+" : "-") + std::string(Tr("Versión compatible"));
        std::thread([totals, version]
        {
            std::vector<std::string> lines;
            std::error_code ec, entryError;
            const fs::path root = GameDir();
            const auto has = [&](const char* name) { return fs::exists(root / name, entryError) ? "+" : "-"; };
            lines.push_back(std::string(has("default.xex")) + "default.xex");
            lines.push_back(version);
            uint64_t files = 0, bytes = 0;
            for (auto it = fs::recursive_directory_iterator(root, ec); !ec && it != fs::recursive_directory_iterator();
                 it.increment(ec))
            {
                if (it->is_regular_file(entryError))
                {
                    ++files;
                    bytes += it->file_size(entryError);
                }
            }
            const std::string size = Decimal(bytes / (1024.0 * 1024 * 1024), 2);
            lines.push_back(fmt::vformat(totals, fmt::make_format_args(files, size)));
            std::lock_guard lock(g.check.mutex);
            g.check.lines = std::move(lines);
            g.check.running = false;
        }).detach();
    }

    // ---------- Jugar ----------

    void WriteSwitch(const char* name, const std::string& value)
    {
        if (!WriteText(External() / name, value + "\n"))
            LOGFN_WARNING("launcher: files/{} could not be written", name);
    }

    // The files/ switches the game reads at its start (rexglue_glue/graphics.cpp,
    // os/background.cpp, os/vk_driver.cpp).
    void WriteSwitches()
    {
        WriteSwitch("bg_pause", g.config.bgPause == 0 ? "1" : "0");
        std::error_code ec;
        const std::string driver = ActiveDriver();
        // Mali: no file for the phone's driver (as before PanVK), "custom" for an imported one.
        if (g.adreno ? g.config.driver == "auto" : driver == "system")
            fs::remove(External() / "vk_driver", ec);
        else if (driver == "system" || driver == "turnip")
            WriteSwitch("vk_driver", driver);
        else if (const Driver* imported = ImportedDriver(driver))
            WriteSwitch("vk_driver", "custom\n" + imported->dir + "\n" + imported->library);
    }

    // The game's options (MainActivity and android_app.cpp read them).
    std::string GameOptions()
    {
        static const char* const alpha[] = {"0.25", "0.5", "0.75", "1"};
        static const char* const scale[] = {"0.85", "1", "1.2"};
        static const int touch[] = {2, 1, 0};
        const Config& c = g.config;
        std::string options = fmt::format("XPORT_LANGUAGE={} XPORT_FPS={} XPORT_TOUCH={} XPORT_TOUCH_ALPHA={} XPORT_TOUCH_SCALE={} "
                           "XPORT_TOUCH_HAPTIC={}",
            kLanguages[g.ui].id, c.fps, touch[c.touch], alpha[c.opacity], scale[c.size], c.vibration == 0 ? 1 : 0);
#if XPORT_TITLE_ID == 0x4D5308AB
        // Gráficos: 1 on, 0 off (games/gears_of_war_3/game.cpp reads them).
        options += fmt::format(" XPORT_SHADOWS={} XPORT_EFFECTS={}", c.shadows == 0 ? 1 : 0, c.effects == 0 ? 1 : 0);
#endif
        // Gráficos' mode (Halo 4: TitleGraphicsMode in d3d_hooks.cpp).
        options += c.graphics == 0 ? " XPORT_GRAPHICS=rendimiento" : " XPORT_GRAPHICS=calidad";
#if XPORT_TITLE_ID == 0x4D530919
        // Halo 4: Bloom (rexglue_glue/graphics.cpp).
        options += fmt::format(" XPORT_BLOOM={}", c.bloom);
#endif
        // FGA: 1 x2 (the presenter's FgaMode); its frames show in the FPS counter as "FG".
        if (c.fga != 0)
            options += fmt::format(" XPORT_FGA={}", c.fga);
        // API gráfica: the OpenGL ES 3.2 renderer (rexglue_glue/graphics.cpp falls back to Vulkan
        // if the phone has none). Not while its section is hidden.
        if (kShowGles && c.api == 1)
            options += " XPORT_GPU_API=gles";
        return options;
    }

    void Play()
    {
        if (g.playing)
            return;
        if (g.importing)
        {
            Toast("Espera a que termine la importación", 1);
            return;
        }
        if (const Notice* block = Blocking())
        {
            Toast(block->text, 2);
            return;
        }
#if XPORT_TITLE_ID == 0x4D530919
        // The first Jugar with this game (or after a new runtime cache version): AssetForge prepares
        // it, and PollPrepare comes back here when it ends well.
        if (g.preparing)
            return;
        if (!g.prepareSkipped && PrepareNeeded())
        {
            if (PrepareStart())
            {
                g.preparing = true;
                g.prepareStart = g.remarkStart = g.clock;
                g.texturesStart = -1;
                g.texturesFirst = 0;
                g.remark = 0;
                LOGN("launcher: play waits for AssetForge");
            }
            return;
        }
#endif
        const std::string today = Now("%Y-%m-%d");
        if (!g.saves.empty() && (g.config.autoBackup == 1 || (g.config.autoBackup == 2 && g.config.lastBackupDay != today)))
        {
            if (MakeBackup("auto"))
                g.config.lastBackupDay = today;
        }
        WriteSwitches();
        SaveConfig();
        const std::string options = GameOptions();
        LOGFN("launcher: play (driver {}): {}", ActiveDriver(), options);
        g.playing = true;
        RequestPlay(options);
    }

    void Go(Page page)
    {
        if (page == g.page)
            return;
        g.page = page;
        g.pageStart = g.clock;
        g.confirm.clear();
        g.resetScroll = true;
        g.scroll = {};
        if (page == Page::Crash)
        {
            const fs::path path = External() / "crash.txt";
            g.crash = ReadText(path, 24 * 1024);
            g.crashDate.clear();
            struct stat info{};
            if (stat(path.c_str(), &info) == 0)
            {
                tm local{};
                localtime_r(&info.st_mtime, &local);
                char text[32];
                strftime(text, sizeof(text), "%d/%m/%Y %H:%M", &local);
                g.crashDate = text;
            }
        }
        if (page == Page::Saves)
        {
            ScanSaves();
            ScanBackups();
        }
        if (page == Page::Games)
        {
            ScanGame();
            BuildNotices();
        }
        if (page == Page::Patches)
            ScanPatches();
    }

    // ---------- drawing ----------

    float Dp(float value) { return value * g.dp; }

    ImDrawList* DrawList() { return g.drawList ? g.drawList : ImGui::GetWindowDrawList(); }

    ImU32 Rgba(int r, int gr, int b, float a)
    {
        return IM_COL32(r, gr, b, int(std::clamp(a * g.fade, 0.f, 1.f) * 255 + 0.5f));
    }
    ImU32 White(float a) { return Rgba(255, 255, 255, a); }
#if defined(XPORT_LAUNCHER_ACCENT) && defined(XPORT_LAUNCHER_TINT)
    // The game's own colours (0xRRGGBB in its game.cmake, with its own background).
    ImU32 Hex(uint32_t rgb, float a) { return Rgba(int(rgb >> 16 & 255), int(rgb >> 8 & 255), int(rgb & 255), a); }
    ImU32 Accent(float a) { return Hex(XPORT_LAUNCHER_ACCENT, a); }
    ImU32 Tint(float a) { return Hex(XPORT_LAUNCHER_TINT, a); }
#else
    ImU32 Accent(float a) { return g.adreno ? Rgba(255, 84, 84, a) : Rgba(70, 150, 255, a); }
    ImU32 Tint(float a) { return g.adreno ? Rgba(42, 10, 14, a) : Rgba(8, 20, 44, a); }
#endif
    ImU32 Level(int level, float a)
    {
        // Information is grey: the Adreno accent is red, the colour of the errors.
        return level >= 2 ? Rgba(255, 82, 82, a) : level == 1 ? Rgba(255, 190, 60, a) : Rgba(120, 130, 148, a);
    }

    ImTextureID TextureOf(const Texture& texture) { return ImTextureID(texture.id); }

    ImVec2 CoverUv(ImVec2 p) { return (p - g.coverOrigin) / g.coverSize; }

    float FontSize(Font font) { return g.fonts[font] ? g.fonts[font]->FontSize : Dp(kFontDp[font]); }

    // The size of a text as shown (translated; MeasureShown: already translated).
    ImVec2 MeasureShown(Font font, std::string_view text, float wrap = 0)
    {
        ImFont* f = g.fonts[font];
        return f ? f->CalcTextSizeA(f->FontSize, FLT_MAX, wrap, text.data(), text.data() + text.size()) : ImVec2();
    }

    ImVec2 Measure(Font font, std::string_view text, float wrap = 0) { return MeasureShown(font, Tr(text), wrap); }

    // The translated text cut with an ellipsis to fit width (0: no limit).
    std::string Fit(Font font, std::string_view source, float width)
    {
        const std::string text(Tr(source));
        if (width <= 0 || MeasureShown(font, text).x <= width)
            return text;
        std::string cut = text;
        while (!cut.empty())
        {
            size_t size = cut.size() - 1;
            while (size > 0 && (uint8_t(cut[size]) & 0xC0) == 0x80)
                --size;
            cut.resize(size);
            while (!cut.empty() && cut.back() == ' ')
                cut.pop_back();
            if (MeasureShown(font, cut + "…").x <= width)
                return cut + "…";
        }
        return "…";
    }

    void TextShown(Font font, ImVec2 pos, ImU32 color, const std::string& text)
    {
        if (ImFont* f = g.fonts[font])
            DrawList()->AddText(f, f->FontSize, ImFloor(pos), color, text.c_str());
    }

    // The text translated (Tr) and cut to width.
    void Text(Font font, ImVec2 pos, ImU32 color, std::string_view text, float width = 0)
    {
        TextShown(font, pos, color, Fit(font, text, width));
    }

    void TextCentered(Font font, ImVec2 center, ImU32 color, std::string_view text, float width = 0)
    {
        const std::string shown = Fit(font, text, width);
        TextShown(font, center - MeasureShown(font, shown) * 0.5f, color, shown);
    }

    // Translated and wrapped to width; returns the height used.
    float TextWrapped(Font font, ImVec2 pos, ImU32 color, std::string_view source, float width)
    {
        ImFont* f = g.fonts[font];
        if (!f)
            return 0;
        const std::string_view text = Tr(source);
        DrawList()->AddText(f, f->FontSize, ImFloor(pos), color, text.data(), text.data() + text.size(), width);
        return MeasureShown(font, text, width).y;
    }

    // The path of a triangle whose corners are rounded with radius r (the play mark).
    void RoundedTrianglePath(ImDrawList* dl, const ImVec2 (&p)[3], float r)
    {
        dl->PathClear();
        for (int i = 0; i < 3; ++i)
        {
            const ImVec2 v = p[i], toPrevious = p[(i + 2) % 3] - v, toNext = p[(i + 1) % 3] - v;
            const ImVec2 a = toPrevious / ImSqrt(ImLengthSqr(toPrevious)), b = toNext / ImSqrt(ImLengthSqr(toNext));
            const float half = std::acos(std::clamp(ImDot(a, b), -1.f, 1.f)) / 2;
            // The corner's circle touches both edges; its arc runs between the two touching points.
            const ImVec2 bisector = (a + b) / ImSqrt(ImLengthSqr(a + b));
            const ImVec2 c = v + bisector * (r / std::sin(half));
            const ImVec2 t1 = v + a * (r / std::tan(half)), t2 = v + b * (r / std::tan(half));
            const float from = std::atan2(t1.y - c.y, t1.x - c.x);
            float sweep = std::atan2(t2.y - c.y, t2.x - c.x) - from;
            sweep = sweep > IM_PI ? sweep - 2 * IM_PI : sweep < -IM_PI ? sweep + 2 * IM_PI : sweep;
            dl->PathArcTo(c, r, from, from + sweep, 6);
        }
    }

    // The icons, drawn on a 24x24 grid scaled to size.
    void DrawIcon(Icon icon, ImVec2 center, float size, ImU32 color)
    {
        ImDrawList* dl = DrawList();
        const float s = size / 24, thickness = std::max(1.f, 1.9f * s);
        const auto P = [&](float x, float y) { return center + ImVec2((x - 12) * s, (y - 12) * s); };
        const auto Line = [&](std::initializer_list<ImVec2> points, bool closed = false)
        {
            dl->PathClear();
            for (const ImVec2& p : points)
                dl->PathLineTo(P(p.x, p.y));
            dl->PathStroke(color, closed ? ImDrawFlags_Closed : ImDrawFlags_None, thickness);
        };
        const auto Circle = [&](float x, float y, float r, bool filled = false)
        {
            if (filled)
                dl->AddCircleFilled(P(x, y), r * s, color);
            else
                dl->AddCircle(P(x, y), r * s, color, 0, thickness);
        };
        const auto Arc = [&](float x, float y, float r, float from, float to)
        {
            dl->PathClear();
            dl->PathArcTo(P(x, y), r * s, from, to);
            dl->PathStroke(color, ImDrawFlags_None, thickness);
        };
        const auto Box = [&](float x0, float y0, float x1, float y1, float r)
        {
            dl->AddRect(P(x0, y0), P(x1, y1), color, r * s, ImDrawFlags_None, thickness);
        };
        constexpr float pi = IM_PI;
        switch (icon)
        {
        case Icon::Play:
        {
            // A line icon like the others, with rounded corners; the centroid (x 12) on the centre.
            const ImVec2 points[3] = {P(8.25f, 5.5f), P(19.5f, 12), P(8.25f, 18.5f)};
            RoundedTrianglePath(dl, points, 1.5f * s);
            dl->PathStroke(color, ImDrawFlags_Closed, thickness);
            break;
        }
        case Icon::Graphics:
            Line({{4, 7}, {20, 7}});
            Line({{4, 12}, {20, 12}});
            Line({{4, 17}, {20, 17}});
            Circle(9, 7, 2.4f, true);
            Circle(15, 12, 2.4f, true);
            Circle(10, 17, 2.4f, true);
            break;
        case Icon::Saves:
            Box(4.5f, 4.5f, 19.5f, 19.5f, 2.5f);
            Line({{8, 4.5f}, {8, 9}, {15, 9}, {15, 4.5f}});
            Box(7.5f, 13.5f, 16.5f, 19.5f, 1);
            break;
        case Icon::Gpu:
            Box(6, 6, 18, 18, 2);
            Box(9.5f, 9.5f, 14.5f, 14.5f, 0.5f);
            for (const float v : {9.f, 15.f})
            {
                Line({{v, 3}, {v, 6}});
                Line({{v, 18}, {v, 21}});
                Line({{3, v}, {6, v}});
                Line({{18, v}, {21, v}});
            }
            break;
        case Icon::Controls:
            Box(2.5f, 7.5f, 21.5f, 17.5f, 5);
            Line({{8, 10.5f}, {8, 15}});
            Line({{5.75f, 12.75f}, {10.25f, 12.75f}});
            Circle(15.5f, 11.5f, 1.2f, true);
            Circle(17.8f, 14, 1.2f, true);
            break;
        case Icon::System:
            Circle(12, 12, 3.2f);
            for (int i = 0; i < 8; ++i)
            {
                const float angle = i * pi / 4;
                Line({{12 + std::cos(angle) * 6.5f, 12 + std::sin(angle) * 6.5f},
                    {12 + std::cos(angle) * 9.5f, 12 + std::sin(angle) * 9.5f}});
            }
            break;
        case Icon::Credits:
            Line({{12, 3.5f}, {14.6f, 8.8f}, {20.5f, 9.7f}, {16.2f, 13.8f}, {17.2f, 19.6f}, {12, 16.9f}, {6.8f, 19.6f},
                     {7.8f, 13.8f}, {3.5f, 9.7f}, {9.4f, 8.8f}},
                true);
            break;
        case Icon::Back:
            Line({{15, 5}, {8, 12}, {15, 19}});
            break;
        case Icon::Chevron:
            Line({{9, 5}, {16, 12}, {9, 19}});
            break;
        case Icon::Check:
            Line({{5, 12.5f}, {9.5f, 17}, {19, 7.5f}});
            break;
        case Icon::Cross:
            Line({{6.5f, 6.5f}, {17.5f, 17.5f}});
            Line({{17.5f, 6.5f}, {6.5f, 17.5f}});
            break;
        case Icon::Lock:
            Box(5, 11, 19, 20, 2);
            Line({{8, 11}, {8, 8}});
            Arc(12, 8, 4, pi, 2 * pi);
            Line({{16, 8}, {16, 11}});
            break;
        case Icon::Pencil:
            Line({{4, 20}, {8, 20}, {19, 9}, {15, 5}, {4, 16}}, true);
            break;
        case Icon::Bell:
            Line({{5.5f, 16.5f}, {18.5f, 16.5f}});
            Line({{7, 16.5f}, {7, 11}});
            Arc(12, 11, 5, pi, 2 * pi);
            Line({{17, 11}, {17, 16.5f}});
            Circle(12, 19.4f, 1.5f, true);
            break;
        case Icon::Warning:
            Line({{12, 3.5f}, {21.5f, 20}, {2.5f, 20}}, true);
            Line({{12, 9.5f}, {12, 14}});
            Circle(12, 17, 1.2f, true);
            break;
        case Icon::Info:
            Circle(12, 12, 9);
            Line({{12, 11}, {12, 16.5f}});
            Circle(12, 7.8f, 1.2f, true);
            break;
        case Icon::Bolt:
            Line({{13.5f, 2.5f}, {5, 13.5f}, {11.5f, 13.5f}, {10.5f, 21.5f}, {19, 10}, {12.5f, 10}}, true);
            break;
        case Icon::Gauge:
            Arc(12, 15, 8.5f, pi, 2 * pi);
            Line({{12, 15}, {16.5f, 9.5f}});
            Circle(12, 15, 1.6f, true);
            break;
        case Icon::Dot:
            Circle(12, 12, 8.5f);
            Circle(12, 12, 3.2f, true);
            break;
        case Icon::Sparkle:
            Line({{12, 3}, {14, 10}, {21, 12}, {14, 14}, {12, 21}, {10, 14}, {3, 12}, {10, 10}}, true);
            break;
        case Icon::Console:
            Box(2.5f, 7, 21.5f, 17, 3.5f);
            Circle(12, 12, 2.6f);
            Line({{5.5f, 10}, {7.5f, 10}});
            break;
        case Icon::Trash:
            Line({{4.5f, 7}, {19.5f, 7}});
            Line({{9.5f, 7}, {9.5f, 4.5f}, {14.5f, 4.5f}, {14.5f, 7}});
            Line({{6.5f, 7}, {7.5f, 20}, {16.5f, 20}, {17.5f, 7}});
            Line({{10.5f, 10.5f}, {10.5f, 16.5f}});
            Line({{13.5f, 10.5f}, {13.5f, 16.5f}});
            break;
        case Icon::Restore:
            Arc(12, 12, 7.5f, pi, 2.75f * pi);
            Line({{2, 9.5f}, {4.5f, 12.3f}, {7.3f, 10}});
            break;
        case Icon::Import:
            Line({{12, 4}, {12, 15}});
            Line({{7, 10.5f}, {12, 15.5f}, {17, 10.5f}});
            Line({{5, 19.5f}, {19, 19.5f}});
            break;
        case Icon::Copy:
            Box(8.5f, 8.5f, 19.5f, 19.5f, 2);
            Line({{15.5f, 8.5f}, {15.5f, 4.5f}, {4.5f, 4.5f}, {4.5f, 15.5f}, {8.5f, 15.5f}});
            break;
        }
    }

    // Jugar's icon, the same as the pages' tiles (Tile): a white line icon on a disc of the GPU's
    // colour; a lock on red when something blocks the game (blocked), on glass when it cannot start.
    void PlayButton(ImVec2 center, float radius, bool ready, bool blocked)
    {
        DrawList()->AddCircleFilled(center, radius, ready ? Accent(0.30f) : blocked ? Rgba(255, 82, 82, 0.30f) : White(0.10f));
        DrawIcon(ready ? Icon::Play : Icon::Lock, center, radius * 1.1f, White(ready || blocked ? 1 : 0.8f));
    }

    // A liquid-glass panel: the blurred background under it, the GPU's tint, a rim of light.
    void Glass(ImVec2 a, ImVec2 b, float rounding, bool selected = false, bool held = false, ImU32 wash = 0)
    {
        ImDrawList* dl = DrawList();
        if (g.blurred.id)
            dl->AddImageRounded(TextureOf(g.blurred), a, b, CoverUv(a), CoverUv(b), White(1), rounding);
        dl->AddRectFilled(a, b, Tint(0.46f), rounding);
        if (wash)
            dl->AddRectFilled(a, b, wash, rounding);
        if (selected)
            dl->AddRectFilled(a, b, Accent(0.30f), rounding);
        if (held)
            dl->AddRectFilled(a, b, White(0.10f), rounding);
        dl->AddRect(a, b, selected ? Accent(0.95f) : White(0.17f), rounding, ImDrawFlags_None, selected ? Dp(2) : Dp(1.2f));
        dl->AddLine(ImVec2(a.x + rounding, a.y + Dp(1.5f)), ImVec2(b.x - rounding, a.y + Dp(1.5f)), White(0.20f), Dp(1));
    }

    // An invisible button over [a, b]: true when tapped (not when the finger scrolled, nor when it
    // only stopped a fling) or activated with the pad. held: the finger is on it.
    bool Hit(const char* id, ImVec2 a, ImVec2 b, bool* held = nullptr, bool enabled = true)
    {
        ImGui::SetCursorScreenPos(a);
        if (!enabled)
            ImGui::BeginDisabled();
        const bool pressed = ImGui::InvisibleButton(id, ImMax(b - a, ImVec2(1, 1)));
        if (!enabled)
            ImGui::EndDisabled();
        if (held)
            *held = enabled && ImGui::IsItemActive() && !g.scroll.dragging;
        if (!pressed || !enabled)
            return false;
        const ImGuiIO& io = ImGui::GetIO();
        return !io.MouseReleased[0] || (io.MouseDragMaxDistanceSqr[0] <= Dp(12) * Dp(12) && !g.scroll.stopped);
    }

    // The pad's focus around the item just submitted.
    void FocusRing(ImVec2 a, ImVec2 b, float rounding)
    {
        if (!g.touch && ImGui::IsItemFocused())
        {
            const ImVec2 out(Dp(3), Dp(3));
            DrawList()->AddRect(a - out, b + out, Rgba(255, 255, 255, 0.95f), rounding + Dp(3), ImDrawFlags_None, Dp(2.5f));
        }
    }

    float PillHeight() { return Dp(48); }

    // A row of choices; returns the chosen index.
    int Segmented(const char* id, ImVec2 a, float width, const Options& options, int value, bool enabled = true)
    {
        const int count = int(options.size());
        const float gap = Dp(6), height = PillHeight();
        const float pill = (width - gap * (count - 1)) / count;
        Font font = kBody;
        for (const char* option : options)
        {
            if (Measure(kBody, option).x > pill - Dp(14))
                font = kSmall;
        }
        ImGui::PushID(id);
        int chosen = value;
        for (int i = 0; i < count; ++i)
        {
            const ImVec2 pa = a + ImVec2(i * (pill + gap), 0), pb = pa + ImVec2(pill, height);
            ImGui::PushID(i);
            bool held = false;
            const bool tapped = Hit("##option", pa, pb, &held, enabled);
            ImGui::PopID();
            const bool selected = i == value;
            ImDrawList* dl = DrawList();
            dl->AddRectFilled(pa, pb, selected ? Accent(enabled ? 0.92f : 0.45f) : White(held ? 0.18f : 0.07f), height / 2);
            if (!selected)
                dl->AddRect(pa, pb, White(0.13f), height / 2, ImDrawFlags_None, Dp(1));
            TextCentered(font, (pa + pb) * 0.5f, White(selected ? 1 : enabled ? 0.82f : 0.4f), options[i], pill - Dp(10));
            FocusRing(pa, pb, height / 2);
            if (tapped)
                chosen = i;
        }
        ImGui::PopID();
        return chosen;
    }

    // A pill-shaped button; icon is optional.
    float ButtonWidth(const char* label, bool icon) { return Measure(kBody, label).x + Dp(36) + (icon ? Dp(28) : 0); }

    bool Button(const char* id, ImVec2 a, float width, const char* label, const Icon* icon, ImU32 fill, bool enabled = true)
    {
        const ImVec2 b = a + ImVec2(width, Dp(46));
        bool held = false;
        const bool tapped = Hit(id, a, b, &held, enabled);
        ImDrawList* dl = DrawList();
        const float rounding = Dp(23);
        dl->AddRectFilled(a, b, fill, rounding);
        if (held)
            dl->AddRectFilled(a, b, White(0.14f), rounding);
        dl->AddRect(a, b, White(0.16f), rounding, ImDrawFlags_None, Dp(1));
        const ImVec2 size = Measure(kBody, label);
        float x = a.x + (width - size.x - (icon ? Dp(28) : 0)) / 2;
        const float center = (a.y + b.y) / 2;
        const ImU32 color = White(enabled ? 1 : 0.4f);
        if (icon)
        {
            DrawIcon(*icon, ImVec2(x + Dp(10), center), Dp(20), color);
            x += Dp(28);
        }
        Text(kBody, ImVec2(x, center - size.y / 2), color, label);
        FocusRing(a, b, rounding);
        return tapped;
    }

    // A button that asks again: the first tap turns it into "¿Seguro?" for 4 s, the second acts.
    bool ConfirmButton(const std::string& key, ImVec2 a, float width, const char* label, Icon icon, bool danger)
    {
        const bool asking = g.confirm == key && g.clock - g.confirmTime < 4;
        const ImU32 fill = asking ? Rgba(230, 60, 60, 0.9f) : danger ? Rgba(255, 80, 80, 0.20f) : White(0.10f);
        if (!Button(key.c_str(), a, width, asking ? "¿Seguro?" : label, &icon, fill))
            return false;
        if (asking)
        {
            g.confirm.clear();
            return true;
        }
        g.confirm = key;
        g.confirmTime = g.clock;
        return false;
    }

    float ConfirmWidth(const char* label) { return std::max(ButtonWidth(label, true), ButtonWidth("¿Seguro?", true)); }

    // Cards in columns inside a scrolling page.
    struct Grid
    {
        ImVec2 origin;
        float width = 0, gap = 0, y = 0, rowHeight = 0;
        int columns = 1, column = 0;

        float CellWidth(int span = 1) const
        {
            span = std::min(span, columns);
            const float cell = (width - gap * (columns - 1)) / columns;
            return cell * span + gap * (span - 1);
        }
        ImVec2 Place(float height, int span = 1)
        {
            span = std::min(span, columns);
            if (column + span > columns)
                NewRow();
            const ImVec2 at = origin + ImVec2(column * (CellWidth() + gap), y);
            column += span;
            rowHeight = std::max(rowHeight, height);
            return at;
        }
        void NewRow()
        {
            if (column > 0)
                y += rowHeight + gap;
            column = 0;
            rowHeight = 0;
        }
        float End()
        {
            NewRow();
            return y;
        }
    };

    void Section(Grid& grid, const char* title)
    {
        grid.NewRow();
        grid.y += Dp(6);
        Text(kTitle, grid.origin + ImVec2(Dp(6), grid.y), White(0.95f), title);
        grid.y += FontSize(kTitle) + Dp(12);
    }

    void Card(ImVec2 a, ImVec2 b, ImU32 wash = 0) { Glass(a, b, Dp(20), false, false, wash); }

    float SettingHeight() { return Dp(16) + FontSize(kBody) + Dp(12) + PillHeight() + Dp(16); }

    // A card with a label and its choices; true when the value changed.
    bool SettingCard(Grid& grid, const char* id, const char* label, const Options& options, int& value, int span = 1)
    {
        const float height = SettingHeight(), width = grid.CellWidth(span);
        const ImVec2 a = grid.Place(height, span);
        Card(a, a + ImVec2(width, height));
        Text(kBody, a + ImVec2(Dp(18), Dp(16)), White(0.92f), label, width - Dp(36));
        const int chosen = Segmented(id, a + ImVec2(Dp(14), Dp(16) + FontSize(kBody) + Dp(12)), width - Dp(28), options, value);
        if (chosen == value)
            return false;
        value = chosen;
        SaveConfig();
        return true;
    }

    void Tag(ImVec2 a, const std::string& text, ImU32 fill)
    {
        const ImVec2 size = Measure(kSmall, text);
        const ImVec2 b = a + ImVec2(size.x + Dp(18), size.y + Dp(8));
        DrawList()->AddRectFilled(a, b, fill, (b.y - a.y) / 2);
        Text(kSmall, a + ImVec2(Dp(9), Dp(4)), White(1), text);
    }

    float TagWidth(const std::string& text) { return Measure(kSmall, text).x + Dp(18); }

    // ---------- pages ----------

    void SavesPage(Grid& grid)
    {
        // Copies: automatic ones and a copy now.
        {
            const float height = SettingHeight(), width = grid.CellWidth(2);
            const ImVec2 a = grid.Place(height, 2);
            Card(a, a + ImVec2(width, height));
            Text(kBody, a + ImVec2(Dp(18), Dp(16)), White(0.92f), "Copias automáticas", width - Dp(36));
            const float button = ButtonWidth("Copiar ahora", true);
            const ImVec2 row = a + ImVec2(Dp(14), Dp(16) + FontSize(kBody) + Dp(12));
            const int chosen = Segmented("##auto", row, width - Dp(28) - button - Dp(12), {"Off", "Al jugar", "Diaria"}, g.config.autoBackup);
            if (chosen != g.config.autoBackup)
            {
                g.config.autoBackup = chosen;
                SaveConfig();
            }
            const Icon copy = Icon::Copy;
            if (Button("##backup", ImVec2(a.x + width - Dp(14) - button, row.y + Dp(1)), button, "Copiar ahora", &copy, Accent(0.85f), !g.saves.empty()))
            {
                ScanSaves();
                if (MakeBackup(nullptr))
                    Toast("Copia de seguridad creada");
                else
                    Toast(g.saves.empty() ? "No hay partidas que copiar" : "No se pudo crear la copia", g.saves.empty() ? 1 : 2);
            }
        }

        Section(grid, g.saves.empty() ? "Partidas" : Trf("Partidas ({})", g.saves.size()).c_str());
        const float rowHeight = Dp(16) + FontSize(kBody) + Dp(6) + FontSize(kSmall) + Dp(16) + Dp(46) + Dp(14);
        if (g.saves.empty())
        {
            const ImVec2 a = grid.Place(Dp(72), 2);
            Card(a, a + ImVec2(grid.CellWidth(2), Dp(72)));
            Text(kBody, a + ImVec2(Dp(18), Dp(36) - FontSize(kBody) / 2), White(0.75f), "Todavía no hay partidas guardadas");
        }
        for (size_t i = 0; i < g.saves.size(); ++i)
        {
            const Save& save = g.saves[i];
            const float width = grid.CellWidth();
            const ImVec2 a = grid.Place(rowHeight);
            Card(a, a + ImVec2(width, rowHeight));
            float x = a.x + Dp(18);
            if (!save.episode.empty())
            {
                Tag(ImVec2(x, a.y + Dp(16)), save.episode, Accent(0.7f));
                x += TagWidth(save.episode) + Dp(10);
            }
            Text(kBody, ImVec2(x, a.y + Dp(16)), White(1), save.mission, a.x + width - Dp(18) - x);
            Text(kSmall, a + ImVec2(Dp(18), Dp(16) + FontSize(kBody) + Dp(6)), White(0.65f),
                (save.date.empty() ? save.folder : save.date) + " · " + Size(save.bytes), width - Dp(36));
            const float button = ConfirmWidth("Borrar");
            ImGui::PushID(int(i));
            if (ConfirmButton("delete:" + save.folder, ImVec2(a.x + width - Dp(14) - button, a.y + rowHeight - Dp(14) - Dp(46)),
                    button, "Borrar", Icon::Trash, true))
            {
                const Save copy = save;
                ImGui::PopID();
                DeleteSave(copy);
                return;
            }
            ImGui::PopID();
        }

        Section(grid, g.backups.empty() ? "Copias de seguridad" : Trf("Copias de seguridad ({})", g.backups.size()).c_str());
        if (g.backups.empty())
        {
            const ImVec2 a = grid.Place(Dp(72), 2);
            Card(a, a + ImVec2(grid.CellWidth(2), Dp(72)));
            Text(kBody, a + ImVec2(Dp(18), Dp(36) - FontSize(kBody) / 2), White(0.75f), "Sin copias de seguridad");
        }
        for (size_t i = 0; i < g.backups.size(); ++i)
        {
            const Backup& backup = g.backups[i];
            const float width = grid.CellWidth();
            const ImVec2 a = grid.Place(rowHeight);
            Card(a, a + ImVec2(width, rowHeight));
            Text(kBody, a + ImVec2(Dp(18), Dp(16)), White(1), backup.date, width - Dp(36));
            Text(kSmall, a + ImVec2(Dp(18), Dp(16) + FontSize(kBody) + Dp(6)), White(0.65f),
                Trf("{} · {} {} · {}", Tr(backup.kind), backup.saves, Tr(backup.saves == 1 ? "partida" : "partidas"), Size(backup.bytes)),
                width - Dp(36));
            const float y = a.y + rowHeight - Dp(14) - Dp(46);
            const float remove = ConfirmWidth("Borrar"), restore = ConfirmWidth("Restaurar");
            ImGui::PushID(int(i));
            if (ConfirmButton("remove:" + backup.folder, ImVec2(a.x + width - Dp(14) - remove, y), remove, "Borrar", Icon::Trash, true))
            {
                std::error_code ec;
                fs::remove_all(BackupDir() / backup.folder, ec);
                ImGui::PopID();
                ScanBackups();
                Toast("Copia borrada");
                return;
            }
            if (ConfirmButton("restore:" + backup.folder, ImVec2(a.x + width - Dp(14) - remove - Dp(10) - restore, y), restore,
                    "Restaurar", Icon::Restore, false))
            {
                const Backup copy = backup;
                ImGui::PopID();
                RestoreBackup(copy);
                return;
            }
            ImGui::PopID();
        }
    }

    float ChoiceHeight() { return Dp(16) + FontSize(kBody) + Dp(6) + FontSize(kSmall) + Dp(16); }

    // A selectable row (drivers): its name and an optional tag, no secondary line.
    bool ChoiceRow(Grid& grid, const char* id, const std::string& title, bool selected, bool enabled, const std::string& tag,
        ImU32 tagFill, float reserve = 0)
    {
        const float height = ChoiceHeight();
        const float width = grid.CellWidth();
        const ImVec2 a = grid.Place(height), b = a + ImVec2(width, height);
        bool held = false;
        const bool tapped = Hit(id, a, ImVec2(b.x - reserve, b.y), &held, enabled);
        Glass(a, b, Dp(20), selected, held);
        const float radius = Dp(11), cx = a.x + Dp(18) + radius, cy = (a.y + b.y) / 2;
        ImDrawList* dl = DrawList();
        dl->AddCircle(ImVec2(cx, cy), radius, White(enabled ? 0.7f : 0.3f), 0, Dp(2));
        if (selected)
            dl->AddCircleFilled(ImVec2(cx, cy), radius - Dp(5), White(1));
        const float x = cx + radius + Dp(14);
        const float tagWidth = tag.empty() ? 0 : TagWidth(tag) + Dp(12);
        Text(kBody, ImVec2(x, cy - FontSize(kBody) / 2), White(enabled ? 1 : 0.5f), title, b.x - Dp(18) - reserve - tagWidth - x);
        if (!tag.empty())
            Tag(ImVec2(b.x - Dp(18) - reserve - TagWidth(tag), cy - (FontSize(kSmall) + Dp(8)) / 2), tag, tagFill);
        FocusRing(a, ImVec2(b.x - reserve, b.y), Dp(20));
        return tapped;
    }

    void ChooseDriver(const std::string& id)
    {
        g.config.driver = id;
        SaveConfig();
        BuildNotices();
        Toast(Trf("Driver: {}", id == "auto" ? Trf("automático ({})", DriverName(ActiveDriver())) : DriverName(id)));
    }

    void GlesPanel(Grid& grid);
    void VulkanPanel(Grid& grid);

    void GpuPage(Grid& grid)
    {
#if XPORT_TITLE_ID == 0x4D5308AB
        // Gears of War 3: what can be dropped for speed, applied when the game starts
        // (games/gears_of_war_3/game.cpp).
        Section(grid, "Gráficos");
        SettingCard(grid, "##shadows", "Sombras", {"On", "Off"}, g.config.shadows);
        SettingCard(grid, "##effects", "Efectos", {"On", "Off"}, g.config.effects);
        Section(grid, "GPU");
#endif
        // OpenGL ES hidden: only the Vulkan panel, no tabs.
        if (!kShowGles)
        {
            VulkanPanel(grid);
            return;
        }
        // Two panels, Vulkan and OpenGL ES: each one's GPU, requirements and drivers, and a button to
        // make it the game's renderer. The tab opens on the one in use.
        if (g.gpuTab < 0)
            g.gpuTab = g.config.api;
        {
            const float height = Dp(14) + PillHeight() + Dp(14), width = grid.CellWidth(2);
            const ImVec2 a = grid.Place(height, 2);
            Card(a, a + ImVec2(width, height));
            const int chosen = Segmented("##gputab", a + ImVec2(Dp(14), Dp(14)), width - Dp(28),
                {g.config.api == 0 ? "Vulkan · en uso" : "Vulkan", g.config.api == 1 ? "OpenGL ES · en uso" : "OpenGL ES"}, g.gpuTab);
            g.gpuTab = chosen;
        }
        if (g.gpuTab == 1)
            GlesPanel(grid);
        else
            VulkanPanel(grid);
    }

    // The panel's first card: whether the game uses this renderer, or a button to make it.
    void RendererCard(Grid& grid, int api, const char* name)
    {
        const bool active = g.config.api == api;
        const float height = Dp(16) + Dp(46) + Dp(16), width = grid.CellWidth(2);
        const ImVec2 a = grid.Place(height, 2);
        Card(a, a + ImVec2(width, height), active ? Accent(0.16f) : 0);
        const char* label = "Usar este renderer";
        const float button = ButtonWidth(label, false);
        const std::string text = active ? Trf("El juego usará {}", name) : Trf("El juego usa {}", g.config.api == 0 ? "Vulkan" : "OpenGL ES 3.2");
        Text(kBody, ImVec2(a.x + Dp(18), a.y + (height - FontSize(kBody)) / 2), White(0.92f), text, width - button - Dp(48));
        if (active)
        {
            const char* tag = "En uso";
            Tag(ImVec2(a.x + width - Dp(18) - TagWidth(tag), a.y + (height - FontSize(kSmall) - Dp(8)) / 2), tag, Rgba(40, 170, 90, 0.9f));
        }
        else if (Button("##userenderer", ImVec2(a.x + width - Dp(16) - button, a.y + Dp(16)), button, label, nullptr, Accent(0.85f)))
        {
            g.config.api = api;
            SaveConfig();
            BuildNotices();
            Toast(Trf("Renderer: {}", name));
        }
    }

    void GlesPanel(Grid& grid)
    {
        RendererCard(grid, 1, "OpenGL ES 3.2");
        const bool ok = GlesOk();
        const bool texels = g.gl.vertexStorage < 1;
        // Required, then what only makes it faster or look better.
        struct Row
        {
            const char* label;
            bool met;
            bool required;
        };
        const Row rows[] = {
            {"OpenGL ES 3.2", GlesVersionOk(), true},
            {"Storage buffers (pixel shaders)", g.gl.fragmentStorage > 0, true},
            {texels ? "Memoria en vertex shaders (texture buffer)" : "Memoria en vertex shaders (storage buffers)", GlesVertexMemoryOk(), true},
            {"Partículas de GPU (escritura en vertex shaders)", g.gl.vertexStorage >= 2, false},
            {"Texturas DXT nativas (S3TC)", g.gl.s3tc, false},
            {"Buffers persistentes (buffer storage)", g.gl.bufferStorage, false},
            {"Filtrado anisotrópico", g.gl.anisotropic, false},
        };
        const float rowHeight = Dp(30);
        const float height = Dp(16) + FontSize(kBody) + Dp(10) + std::size(rows) * rowHeight + Dp(10);
        // The GPU, as OpenGL ES sees it.
        {
            const float width = grid.CellWidth();
            const ImVec2 a = grid.Place(height);
            Card(a, a + ImVec2(width, height));
            DrawList()->AddCircleFilled(a + ImVec2(Dp(40), Dp(40)), Dp(22), Accent(0.3f));
            DrawIcon(Icon::Gpu, a + ImVec2(Dp(40), Dp(40)), Dp(26), White(1));
            Text(kTitle, a + ImVec2(Dp(74), Dp(22)), White(1), g.gl.found ? g.gl.renderer : std::string(Tr("Sin OpenGL ES")), width - Dp(92));
            float y = a.y + Dp(76);
            const auto line = [&](const std::string& label, const std::string& value)
            {
                Text(kSmall, ImVec2(a.x + Dp(18), y), White(0.6f), label);
                Text(kBody, ImVec2(a.x + Dp(18), y + FontSize(kSmall) + Dp(2)), White(0.95f), value, width - Dp(36));
                y += FontSize(kSmall) + FontSize(kBody) + Dp(12);
            };
            if (g.gl.found)
            {
                line("Fabricante", g.gl.vendor);
                line("OpenGL ES del sistema", GlesVersionNumber());
                line("Driver del sistema", GlesDriverText());
            }
            line("Driver que usará el juego", g.gl.found ? std::string(Tr("El OpenGL ES del sistema")) : std::string("-"));
        }
        // What the OpenGL ES renderer needs, and what it does without.
        {
            const float width = grid.CellWidth();
            const ImVec2 a = grid.Place(height);
            Card(a, a + ImVec2(width, height));
            Text(kBody, a + ImVec2(Dp(18), Dp(16)), White(0.92f), "Requisitos (OpenGL ES)", width - Dp(36) - TagWidth("No compatible"));
            const char* status = ok ? "Compatible" : "No compatible";
            Tag(ImVec2(a.x + width - Dp(18) - TagWidth(status), a.y + Dp(14)), status, ok ? Rgba(40, 170, 90, 0.9f) : Rgba(220, 60, 60, 0.9f));
            float y = a.y + Dp(16) + FontSize(kBody) + Dp(10);
            for (const Row& row : rows)
            {
                // A missing optional one is not a failure: grey, not red.
                const ImU32 color = row.met ? Rgba(90, 220, 130, 1) : row.required ? Rgba(255, 100, 100, 1) : White(0.45f);
                DrawIcon(row.met ? Icon::Check : Icon::Cross, ImVec2(a.x + Dp(30), y + rowHeight / 2), Dp(18), color);
                Text(kBody, ImVec2(a.x + Dp(50), y + (rowHeight - FontSize(kBody)) / 2), White(row.met ? 0.9f : 0.7f), row.label, width - Dp(68));
                y += rowHeight;
            }
        }
        // What it means on this phone.
        {
            std::string text(Tr("OpenGL ES usa siempre el driver OpenGL del sistema: los drivers Vulkan importados no se aplican. "
                                  "La primera partida traduce y compila los shaders en el móvil (tirones al principio); "
                                  "después se cargan de la caché."));
            if (g.gl.found && texels)
                text.append(" ").append(Tr("En esta GPU los vertex shaders no pueden escribir memoria: las partículas que calcula la GPU no se dibujan."));
            if (g.gl.found && !g.gl.s3tc)
                text.append(" ").append(Tr("Sin S3TC, las texturas DXT se descomprimen en la CPU (carga más lenta, más memoria)."));
            if (!ok)
                text.append(" ").append(Tr("Con esta GPU el juego vuelve a Vulkan al arrancar."));
            const float width = grid.CellWidth(2);
            const float cardHeight = Measure(kSmall, text, width - Dp(36)).y + Dp(32);
            const ImVec2 a = grid.Place(cardHeight, 2);
            Card(a, a + ImVec2(width, cardHeight));
            TextWrapped(kSmall, a + ImVec2(Dp(18), Dp(16)), White(0.8f), text, width - Dp(36));
        }
    }

    void VulkanPanel(Grid& grid)
    {
        RendererCard(grid, 0, "Vulkan");
        const bool ok = SystemDriverOk();
        const float rowHeight = Dp(30);
        const float height = Dp(16) + FontSize(kBody) + Dp(10) + std::size(kRequirements) * rowHeight + Dp(10);
        // The GPU.
        {
            const float width = grid.CellWidth();
            const ImVec2 a = grid.Place(height);
            Card(a, a + ImVec2(width, height));
            DrawList()->AddCircleFilled(a + ImVec2(Dp(40), Dp(40)), Dp(22), Accent(0.3f));
            DrawIcon(Icon::Gpu, a + ImVec2(Dp(40), Dp(40)), Dp(26), White(1));
            Text(kTitle, a + ImVec2(Dp(74), Dp(22)), White(1), GpuName(), width - Dp(92));
            float y = a.y + Dp(76);
            const auto line = [&](const std::string& label, const std::string& value)
            {
                Text(kSmall, ImVec2(a.x + Dp(18), y), White(0.6f), label);
                Text(kBody, ImVec2(a.x + Dp(18), y + FontSize(kSmall) + Dp(2)), White(0.95f), value, width - Dp(36));
                y += FontSize(kSmall) + FontSize(kBody) + Dp(12);
            };
            if (g.gpu && g.gpu->found)
            {
                line("Fabricante", GpuVendorName(g.gpu->vendor));
                line("Vulkan del sistema", fmt::format("{}.{}.{}", g.gpu->api >> 22, (g.gpu->api >> 12) & 0x3FF, g.gpu->api & 0xFFF));
                if (!g.gpu->driver.empty())
                    line("Driver del sistema", g.gpu->driver);
            }
            line("Driver que usará el juego", DriverName(ActiveDriver()));
        }
        // What the renderer needs from the phone's driver.
        {
            const float width = grid.CellWidth();
            const ImVec2 a = grid.Place(height);
            Card(a, a + ImVec2(width, height));
            Text(kBody, a + ImVec2(Dp(18), Dp(16)), White(0.92f), "Requisitos (driver del sistema)", width - Dp(36) - TagWidth("No compatible"));
            const char* status = ok ? "Compatible" : "No compatible";
            Tag(ImVec2(a.x + width - Dp(18) - TagWidth(status), a.y + Dp(14)), status, ok ? Rgba(40, 170, 90, 0.9f) : Rgba(220, 60, 60, 0.9f));
            float y = a.y + Dp(16) + FontSize(kBody) + Dp(10);
            for (const auto& requirement : kRequirements)
            {
                const bool met = g.gpu && g.gpu->found && g.gpu->missing.find(requirement[1]) == std::string::npos;
                DrawIcon(met ? Icon::Check : Icon::Cross, ImVec2(a.x + Dp(30), y + rowHeight / 2), Dp(18),
                    met ? Rgba(90, 220, 130, 1) : Rgba(255, 100, 100, 1));
                Text(kBody, ImVec2(a.x + Dp(50), y + (rowHeight - FontSize(kBody)) / 2), White(met ? 0.9f : 0.75f), requirement[0], width - Dp(68));
                y += rowHeight;
            }
        }

        Section(grid, "Driver Vulkan");
        if (!g.adreno)
        {
            // Mali: the phone's driver or an imported Mesa PanVK (vk_driver.cpp); no Automático or Turnip.
            // Samsung Xclipse the same, with the bundled Mesa RADV below (used by itself when the
            // phone's driver is not compatible: ActiveDriver).
            if (ChoiceRow(grid, "##system", "Driver del sistema", ActiveDriver() == "system", true, ok ? "Compatible" : "No compatible",
                    ok ? Rgba(40, 170, 90, 0.9f) : Rgba(220, 60, 60, 0.9f)))
                ChooseDriver("system");
        }
        else
        {
            if (ChoiceRow(grid, "##auto", "Automático", g.config.driver == "auto", true, "", 0))
                ChooseDriver("auto");
            if (ChoiceRow(grid, "##system", "Driver del sistema", g.config.driver == "system", ok, ok ? "Compatible" : "No compatible",
                    ok ? Rgba(40, 170, 90, 0.9f) : Rgba(220, 60, 60, 0.9f)))
                ChooseDriver("system");
            if (ChoiceRow(grid, "##turnip", kTurnipName, g.config.driver == "turnip", g.turnipPresent, "Incluido", Accent(0.6f)))
                ChooseDriver("turnip");
        }
        for (size_t i = 0; i < g.drivers.size(); ++i)
        {
            const Driver& driver = g.drivers[i];
            ImGui::PushID(int(i));
            const float remove = driver.bundled ? 0.0f : ConfirmWidth("Borrar") + Dp(14);
            // An unusable one says so in its tag; its problem goes to the log. Mali and Xclipse: the
            // one in use is marked (on an Xclipse the bundled RADV may be chosen by itself).
            const bool selected = g.adreno ? g.config.driver == driver.id : ActiveDriver() == driver.id;
            if (ChoiceRow(grid, "##driver", driver.name, selected, driver.usable,
                    !driver.usable ? "No compatible" : driver.bundled ? "Incluido" : "Importado",
                    !driver.usable ? Rgba(220, 60, 60, 0.9f) : driver.bundled ? Accent(0.6f) : White(0.2f), remove))
                ChooseDriver(driver.id);
            // One the APK carries would be unpacked again at the next start: no Borrar.
            if (driver.bundled)
            {
                ImGui::PopID();
                continue;
            }
            // The row just placed: Place has moved past it in its row.
            const ImVec2 at = grid.origin + ImVec2((grid.column - 1) * (grid.CellWidth() + grid.gap), grid.y);
            const float height = ChoiceHeight();
            if (ConfirmButton("driver:" + driver.id, ImVec2(at.x + grid.CellWidth() - remove, at.y + (height - Dp(46)) / 2), remove - Dp(14),
                    "Borrar", Icon::Trash, true))
            {
                std::error_code ec;
                fs::remove_all(DriverDir() / driver.id, ec);
                const std::string name = driver.name;
                ImGui::PopID();
                if (g.config.driver == driver.id)
                    g.config.driver = "auto";
                ScanDrivers();
                SaveConfig();
                BuildNotices();
                Toast(Trf("Driver borrado: {}", name));
                return;
            }
            ImGui::PopID();
        }
        {
            const float height = Dp(16) + Dp(46) + Dp(16), width = grid.CellWidth(2);
            const ImVec2 a = grid.Place(height, 2);
            Card(a, a + ImVec2(width, height));
            const Icon importIcon = Icon::Import;
            const float button = ButtonWidth("Importar driver (.zip)", true);
            Text(kBody, ImVec2(a.x + Dp(18), a.y + (height - FontSize(kBody)) / 2), White(0.85f),
                g.adreno    ? "Drivers Turnip para Adreno"
                : g.xclipse ? "Drivers RADV para Samsung Xclipse (experimental)"
                            : "Drivers PanVK para Mali (experimental)",
                width - button - Dp(48));
            if (Button("##import", ImVec2(a.x + width - Dp(16) - button, a.y + Dp(16)), button, "Importar driver (.zip)", &importIcon, Accent(0.85f)))
                RequestDriverImport();
        }
    }

    void ControlsPage(Grid& grid)
    {
        SettingCard(grid, "##touch", "Controles táctiles", {"Auto", "Siempre", "Nunca"}, g.config.touch);
        SettingCard(grid, "##opacity", "Opacidad de botones", {"25 %", "50 %", "75 %", "100 %"}, g.config.opacity);
        SettingCard(grid, "##size", "Tamaño de botones", {"Pequeño", "Normal", "Grande"}, g.config.size);
        SettingCard(grid, "##vibration", "Vibración", {"On", "Off"}, g.config.vibration);
        const float height = SettingHeight(), width = grid.CellWidth(2);
        const ImVec2 a = grid.Place(height, 2);
        Card(a, a + ImVec2(width, height));
        const ImVec2 center = a + ImVec2(Dp(44), height / 2);
        DrawList()->AddCircleFilled(center, Dp(26), g.gamepad.empty() ? White(0.10f) : Accent(0.85f));
        DrawIcon(Icon::Controls, center, Dp(30), White(1));
        Text(kSmall, ImVec2(a.x + Dp(84), a.y + height / 2 - FontSize(kSmall) - Dp(2)), White(0.6f), "Mando");
        Text(kBody, ImVec2(a.x + Dp(84), a.y + height / 2 + Dp(2)), White(1),
            g.gamepad.empty() ? "Ningún mando conectado" : g.gamepad, width - Dp(102));
    }

#if XPORT_TITLE_ID == 0x4D5308AB || (XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919)
    // Copiar (Último error): the report on the phone's clipboard, after a line with what it ran on,
    // to send it as it is.
    void CopyCrashReport()
    {
        const fs::path path = External() / "crash.txt";
        const std::string report = ReadText(path, 24 * 1024);
        if (report.empty())
        {
            Toast("El informe está vacío.", 1);
            return;
        }
        std::string date;
        struct stat info{};
        if (stat(path.c_str(), &info) == 0)
        {
            tm local{};
            localtime_r(&info.st_mtime, &local);
            char text[32];
            strftime(text, sizeof(text), "%d/%m/%Y %H:%M", &local);
            date = text;
        }
        RequestCopyText(fmt::format("{} v{} · {} · {} · {}\n\n{}", game::Title(), GetPlatform().version, GpuName(),
            GetPlatform().device, date, report));
        Toast("Informe copiado");
    }
#endif

    void SystemPage(Grid& grid)
    {
        SettingCard(grid, "##bgpause", "Pausar en segundo plano", {"On", "Off"}, g.config.bgPause);
        SettingCard(grid, "##fps", "Contador de FPS", {"Off", "Simple", "Detallado"}, g.config.fps);
        {
            Options names = {"Automático"};
            for (const Language& language : kLanguages)
                names.push_back(language.label);
            if (SettingCard(grid, "##language", "Idioma", names, g.config.language, 2))
                ApplyLanguage();
        }
        // The game files.
        {
            std::vector<std::string> lines;
            {
                std::lock_guard lock(g.check.mutex);
                lines = g.check.lines;
            }
            const float width = grid.CellWidth(2);
            const float lineHeight = FontSize(kBody) + Dp(8);
            const float header = Dp(16) + Dp(46) + Dp(12); // the title beside the button
            const float height = header + lines.size() * lineHeight + Dp(10);
            const ImVec2 a = grid.Place(std::max(height, Dp(96)), 2);
            Card(a, a + ImVec2(width, std::max(height, Dp(96))));
            const float button = ButtonWidth("Comprobar", true);
            Text(kBody, a + ImVec2(Dp(18), Dp(16) + (Dp(46) - FontSize(kBody)) / 2), White(0.92f), "Archivos del juego", width - button - Dp(52));
            const Icon check = Icon::Check;
            if (Button("##check", ImVec2(a.x + width - Dp(16) - button, a.y + Dp(16)), button, "Comprobar", &check, White(0.12f), !g.check.running))
            {
                ScanGame();
                BuildNotices();
                StartGameCheck();
            }
            float y = a.y + header;
            for (const std::string& line : lines)
            {
                if (line.empty())
                    continue;
                const bool found = line[0] == '+', missing = line[0] == '-';
                float x = a.x + Dp(18);
                if (found || missing)
                {
                    DrawIcon(found ? Icon::Check : Icon::Cross, ImVec2(x + Dp(9), y + FontSize(kBody) / 2), Dp(18),
                        found ? Rgba(90, 220, 130, 1) : Rgba(255, 100, 100, 1));
                    x += Dp(28);
                }
                Text(kBody, ImVec2(x, y), missing ? Rgba(255, 140, 140, 1) : White(0.85f), line.substr(1), a.x + width - Dp(18) - x);
                y += lineHeight;
            }
        }
        // The last error.
        std::error_code ec;
        const bool crashed = fs::is_regular_file(External() / "crash.txt", ec);
        {
            const float height = SettingHeight(), width = grid.CellWidth();
            const ImVec2 a = grid.Place(height);
            Card(a, a + ImVec2(width, height), crashed ? Rgba(255, 170, 40, 0.12f) : 0);
            Text(kBody, a + ImVec2(Dp(18), Dp(16)), White(0.92f), "Último error", width - Dp(36));
            if (crashed)
            {
                const Icon warning = Icon::Warning;
#if XPORT_TITLE_ID == 0x4D5308AB || (XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919)
                // Copiar beside it: the report on the clipboard, to send it.
                const Icon copy = Icon::Copy;
                const float copyWidth = ButtonWidth("Copiar", true);
                const ImVec2 row = a + ImVec2(Dp(14), Dp(16) + FontSize(kBody) + Dp(12));
                if (Button("##crash", row, width - Dp(28) - copyWidth - Dp(10), "Ver informe", &warning, Rgba(255, 170, 40, 0.5f)))
                    Go(Page::Crash);
                if (Button("##crashcopy", ImVec2(a.x + width - Dp(14) - copyWidth, row.y), copyWidth, "Copiar", &copy, White(0.12f)))
                    CopyCrashReport();
#else
                if (Button("##crash", a + ImVec2(Dp(14), Dp(16) + FontSize(kBody) + Dp(12)), width - Dp(28), "Ver informe", &warning,
                        Rgba(255, 170, 40, 0.5f)))
                    Go(Page::Crash);
#endif
            }
            else
            {
                Text(kBody, a + ImVec2(Dp(18), Dp(16) + FontSize(kBody) + Dp(24)), White(0.6f), "Sin errores registrados", width - Dp(36));
            }
        }
        // Version and reset.
        {
            const float height = SettingHeight(), width = grid.CellWidth();
            const ImVec2 a = grid.Place(height);
            Card(a, a + ImVec2(width, height));
            Text(kBody, a + ImVec2(Dp(18), Dp(16)), White(0.92f), Trf("Versión {}", GetPlatform().version), width - Dp(36));
            const float button = ConfirmWidth("Restablecer ajustes");
            if (ConfirmButton("reset", ImVec2(a.x + width - Dp(14) - button, a.y + height - Dp(14) - Dp(46)), button,
                    "Restablecer ajustes", Icon::Restore, true))
            {
                const bool welcomeShown = g.config.welcomeShown; // not a setting: it stays shown
                g.config = Config{};
                g.config.welcomeShown = welcomeShown;
                SaveConfig();
                ApplyLanguage();
                Toast("Ajustes restablecidos");
            }
        }
    }

    // Gráficos: the mode. Rendimiento and Calidad change nothing yet (see Config::graphics).
    void GraphicsPage(Grid& grid)
    {
        SettingCard(grid, "##graphics", "Modo", {"Rendimiento", "Calidad"}, g.config.graphics, 2);
        SettingCard(grid, "##fga", "FGA", {"Off", "x2"}, g.config.fga);
#if XPORT_TITLE_ID == 0x4D530919
        SettingCard(grid, "##bloom", "Bloom", {"Off", "On"}, g.config.bloom);
#endif
    }

    // A patch's status as its tag: the text and its colour.
    std::pair<const char*, ImU32> PatchStatusTag(const std::string& status)
    {
        if (status == "activo") return {"Activo", Rgba(40, 170, 90, 0.9f)};
        if (status == "reiniciar-on") return {"Se activa al reiniciar", Rgba(230, 150, 30, 0.9f)};
        if (status == "reiniciar-off") return {"Se quita al reiniciar", Rgba(230, 150, 30, 0.9f)};
        if (status == "fallo") return {"Desactivado por fallo", Rgba(220, 60, 60, 0.9f)};
        if (status == "carga") return {"No se pudo cargar", Rgba(220, 60, 60, 0.9f)};
        if (status == "obsoleto") return {"Ya incluido en el APK", White(0.2f)};
        if (status == "abi") return {"Necesita un APK nuevo", Rgba(220, 60, 60, 0.9f)};
        if (status == "gpu") return {"No es para esta GPU", Rgba(220, 60, 60, 0.9f)};
        if (status == "api") return {"Necesita un Android más nuevo", Rgba(220, 60, 60, 0.9f)};
        if (status == "base") return {"Para otra versión", Rgba(220, 60, 60, 0.9f)};
        return {"Desactivado", White(0.2f)};
    }

    void PatchesPage(Grid& grid)
    {
        const bool available = PatchesAvailable();
        // What runs, and Importar parche.
        {
            const float height = Dp(16) + Dp(46) + Dp(16), width = grid.CellWidth(2);
            const ImVec2 a = grid.Place(height, 2);
            Card(a, a + ImVec2(width, height));
            const Icon importIcon = Icon::Import;
            const char* label = g.patchBusy ? "Instalando…" : "Importar parche (.zip)";
            const float button = std::max(ButtonWidth("Importar parche (.zip)", true), ButtonWidth("Instalando…", true));
            std::string running;
            for (const PatchItem& patch : g.patches)
            {
                if (patch.id == g.runningPatch)
                    running = patch.name;
            }
            const float lines = FontSize(kBody) + Dp(6) + FontSize(kSmall);
            const float y = a.y + (height - lines) / 2, textWidth = width - button - Dp(52);
            Text(kBody, ImVec2(a.x + Dp(18), y), White(0.95f), Trf("Versión en uso: {}", GetPlatform().version), textWidth);
            Text(kSmall, ImVec2(a.x + Dp(18), y + FontSize(kBody) + Dp(6)), White(0.65f),
                !available ? std::string(Tr("Este APK no admite parches"))
                : running.empty() ? std::string(Tr("Código del APK, sin parche"))
                : Trf("Código del parche {}", running), textWidth);
            if (Button("##importpatch", ImVec2(a.x + width - Dp(16) - button, a.y + Dp(16)), button, label, &importIcon, Accent(0.85f),
                    available && !g.patchBusy))
            {
                g.patchBusy = true;
                RequestPatchImport();
            }
        }
        // A library change waits for the next start.
        if (g.patchRestart)
        {
            const float height = Dp(16) + Dp(46) + Dp(16), width = grid.CellWidth(2);
            const ImVec2 a = grid.Place(height, 2);
            Card(a, a + ImVec2(width, height), Rgba(255, 170, 40, 0.12f));
            const Icon restart = Icon::Restore;
            const float button = ButtonWidth("Reiniciar ahora", true);
            DrawIcon(Icon::Warning, ImVec2(a.x + Dp(30), a.y + height / 2), Dp(22), Rgba(255, 190, 60, 1));
            Text(kBody, ImVec2(a.x + Dp(52), a.y + (height - FontSize(kBody)) / 2), White(0.95f),
                "El código del juego cambia al reiniciar", width - button - Dp(86));
            if (Button("##restart", ImVec2(a.x + width - Dp(16) - button, a.y + Dp(16)), button, "Reiniciar ahora", &restart,
                    Rgba(255, 170, 40, 0.6f), !g.patchBusy))
                RequestRestart();
        }

        Section(grid, g.patches.empty() ? "Parches instalados" : Trf("Parches instalados ({})", g.patches.size()).c_str());
        if (g.patches.empty())
        {
            const ImVec2 a = grid.Place(Dp(72), 2);
            Card(a, a + ImVec2(grid.CellWidth(2), Dp(72)));
            Text(kBody, a + ImVec2(Dp(18), Dp(36) - FontSize(kBody) / 2), White(0.75f), "No hay parches instalados");
        }
        const float tagHeight = FontSize(kSmall) + Dp(8);
        const float rowHeight = Dp(16) + FontSize(kBody) + Dp(10) + tagHeight + Dp(10) + FontSize(kSmall) + Dp(4) + FontSize(kSmall) +
            Dp(14) + Dp(46) + Dp(14);
        for (size_t i = 0; i < g.patches.size(); ++i)
        {
            const PatchItem& patch = g.patches[i];
            const float width = grid.CellWidth();
            const ImVec2 a = grid.Place(rowHeight);
            const auto [statusText, statusFill] = PatchStatusTag(patch.status);
            const bool bad = patch.status == "fallo" || patch.status == "carga";
            Card(a, a + ImVec2(width, rowHeight), bad ? Rgba(255, 82, 82, 0.10f) : 0);
            float y = a.y + Dp(16);
            const std::string version = patch.version.empty() ? std::string() : "v" + patch.version;
            const float versionWidth = version.empty() ? 0 : Measure(kBody, version).x + Dp(10);
            Text(kBody, ImVec2(a.x + Dp(18), y), White(1), patch.name, width - Dp(36) - versionWidth);
            if (!version.empty())
                Text(kBody, ImVec2(a.x + width - Dp(18) - Measure(kBody, version).x, y), White(0.6f), version);
            y += FontSize(kBody) + Dp(10);
            // Tags: its status, who made it, what it changes.
            float x = a.x + Dp(18);
            const auto tag = [&](const std::string& text, ImU32 fill)
            {
                if (x + TagWidth(text) > a.x + width - Dp(18))
                    return;
                Tag(ImVec2(x, y), text, fill);
                x += TagWidth(text) + Dp(8);
            };
            tag(std::string(Tr(statusText)), statusFill);
            tag(std::string(Tr(patch.official ? "Oficial" : "No oficial")), patch.official ? Accent(0.6f) : Rgba(230, 150, 30, 0.8f));
            for (const auto& [kind, label] : {std::pair{"lib", "Código"}, std::pair{"shaders", "Shaders"}, std::pair{"config", "Ajustes"}})
            {
                if (patch.kinds.find(kind) != std::string::npos)
                    tag(std::string(Tr(label)), White(0.16f));
            }
            y += tagHeight + Dp(10);
            Text(kSmall, ImVec2(a.x + Dp(18), y), White(0.8f),
                patch.description.empty() ? std::string(Tr("Sin descripción")) : patch.description, width - Dp(36));
            y += FontSize(kSmall) + Dp(4);
            Text(kSmall, ImVec2(a.x + Dp(18), y), White(0.55f),
                (patch.date.empty() ? std::string() : patch.date + " · ") + Size(patch.bytes), width - Dp(36));
            // Activar / Desactivar and Borrar.
            const float by = a.y + rowHeight - Dp(14) - Dp(46);
            const float remove = ConfirmWidth("Borrar");
            ImGui::PushID(int(i));
            if (ConfirmButton("patch:" + patch.id, ImVec2(a.x + width - Dp(14) - remove, by), remove, "Borrar", Icon::Trash, true) &&
                !g.patchBusy)
            {
                g.patchBusy = true;
                RequestPatchAction("del:" + patch.id);
            }
            const bool on = patch.status == "activo" || patch.status == "reiniciar-on" || patch.status == "base";
            const bool switchable = on || patch.status == "desactivado" || patch.status == "fallo" || patch.status == "carga" ||
                patch.status == "reiniciar-off";
            if (switchable)
            {
                const char* toggle = on ? "Desactivar" : "Activar";
                const Icon icon = on ? Icon::Cross : Icon::Check;
                const float button = std::max(ButtonWidth("Desactivar", true), ButtonWidth("Activar", true));
                if (Button("##toggle", ImVec2(a.x + width - Dp(14) - remove - Dp(10) - button, by), button, toggle, &icon,
                        on ? White(0.12f) : Accent(0.85f), !g.patchBusy))
                {
                    g.patchBusy = true;
                    RequestPatchAction((on ? "off:" : "on:") + patch.id);
                }
            }
            ImGui::PopID();
        }
        // How they work.
        {
            static const char* const kAbout = "Los parches cambian el juego sin reinstalar el APK. El juego del APK no se borra nunca: "
                                              "al desactivar o borrar un parche se vuelve a él. Si el juego se cierra dos veces al "
                                              "arrancar con un parche nuevo, se desactiva solo. Los parches oficiales van firmados; "
                                              "uno sin firma solo puede cambiar ajustes del renderer.";
            const float width = grid.CellWidth(2);
            const float height = Dp(14) + Measure(kSmall, kAbout, width - Dp(36)).y + Dp(14);
            const ImVec2 a = grid.Place(height, 2);
            Card(a, a + ImVec2(width, height));
            TextWrapped(kSmall, a + ImVec2(Dp(18), Dp(14)), White(0.7f), kAbout, width - Dp(36));
        }
    }

    void CreditsPage(Grid& grid)
    {
        {
            const float height = Dp(20) + FontSize(kSmall) + Dp(4) + FontSize(kHuge) + Dp(20), width = grid.CellWidth(grid.columns);
            const ImVec2 a = grid.Place(height, grid.columns);
            Glass(a, a + ImVec2(width, height), Dp(22), true);
            DrawList()->AddCircleFilled(a + ImVec2(Dp(52), height / 2), Dp(30), Accent(0.95f));
            DrawIcon(Icon::Credits, a + ImVec2(Dp(52), height / 2), Dp(32), White(1));
            Text(kSmall, a + ImVec2(Dp(98), Dp(20)), White(0.75f), "Port Android");
            Text(kHuge, a + ImVec2(Dp(98), Dp(20) + FontSize(kSmall) + Dp(4)), White(1), "Jauidev", width - Dp(116));
        }
        const float height = Dp(14) + FontSize(kBody) + Dp(4) + FontSize(kSmall) + Dp(14);
        for (const auto& credit : kCredits)
        {
            const float width = grid.CellWidth();
            const ImVec2 a = grid.Place(height);
            Card(a, a + ImVec2(width, height));
            Text(kBody, a + ImVec2(Dp(16), Dp(14)), White(1), credit[0], width - Dp(32));
            Text(kSmall, a + ImVec2(Dp(16), Dp(14) + FontSize(kBody) + Dp(4)), White(0.65f), credit[1], width - Dp(32));
        }
        {
            const std::string legal = Trf("Port no oficial de {}: necesitas tu propia copia del juego. El juego y sus marcas pertenecen a sus propietarios.",
                game::Title());
            const float width = grid.CellWidth(grid.columns);
            const float height = Measure(kSmall, legal, width - Dp(36)).y + Dp(28);
            const ImVec2 a = grid.Place(height, grid.columns);
            Card(a, a + ImVec2(width, height));
            TextWrapped(kSmall, a + ImVec2(Dp(18), Dp(14)), White(0.7f), legal, width - Dp(36));
        }
    }

    void CrashPage(Grid& grid)
    {
        const float width = grid.CellWidth(grid.columns);
        const std::string text = g.crash.empty() ? "El informe está vacío." : g.crash;
        {
            const float height = Dp(16) + Dp(46) + Dp(16);
            const ImVec2 a = grid.Place(height, grid.columns);
            Card(a, a + ImVec2(width, height), Rgba(255, 170, 40, 0.10f));
#if XPORT_TITLE_ID == 0x4D5308AB || (XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919)
            // Copiar beside Borrar informe: the report on the clipboard, to send it.
            const float copyWidth = ButtonWidth("Copiar", true) + Dp(10);
#else
            const float copyWidth = 0;
#endif
            Text(kBody, ImVec2(a.x + Dp(18), a.y + (height - FontSize(kBody)) / 2), White(0.92f), g.crashDate.empty() ? "Último error"
                : Trf("Último error · {}", g.crashDate), width - ConfirmWidth("Borrar informe") - copyWidth - Dp(48));
            const float button = ConfirmWidth("Borrar informe");
#if XPORT_TITLE_ID == 0x4D5308AB || (XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919)
            const Icon copy = Icon::Copy;
            if (Button("##crashcopy", ImVec2(a.x + width - Dp(16) - button - copyWidth, a.y + Dp(16)), copyWidth - Dp(10), "Copiar",
                    &copy, White(0.12f)))
                CopyCrashReport();
#endif
            if (ConfirmButton("crash", ImVec2(a.x + width - Dp(16) - button, a.y + Dp(16)), button, "Borrar informe", Icon::Trash, true))
            {
                std::error_code ec;
                fs::remove(External() / "crash.txt", ec);
                BuildNotices();
                Toast("Informe borrado");
                Go(Page::System);
                return;
            }
        }
        const float height = Measure(kSmall, text, width - Dp(36)).y + Dp(32);
        const ImVec2 a = grid.Place(height, grid.columns);
        Card(a, a + ImVec2(width, height));
        TextWrapped(kSmall, a + ImVec2(Dp(18), Dp(16)), White(0.85f), text, width - Dp(36));
    }

    // The game in Juego: tapped when it can start, Jugar;
    // otherwise the reason (note) as a toast, or, without one, true for the caller to act.
    bool GameTile(const char* id, ImVec2 a, ImVec2 b, const char* title, Font font, int game, bool ready, bool found, const std::string& status,
        const std::string& note)
    {
        bool held = false;
        const bool tapped = Hit(id, a, b, &held);
        const float rounding = Dp(26), pad = Dp(22), width = b.x - a.x;
        Glass(a, b, rounding, ready, held);
        const float radius = std::clamp((b.y - a.y) * 0.13f, Dp(24), Dp(36));
        const ImVec2 center = a + ImVec2(pad + radius, pad + radius);
        PlayButton(center, radius, ready, false);
        Tag(ImVec2(b.x - pad - TagWidth(status), a.y + pad), status,
            ready ? Rgba(40, 170, 90, 0.9f) : found ? Rgba(255, 170, 40, 0.75f) : White(0.18f));
        // The name and its tag only; note (why it cannot start) is the toast of a tap.
        Text(font, ImVec2(a.x + pad, b.y - pad - FontSize(font)), White(ready ? 1 : 0.75f), title, width - 2 * pad);
        FocusRing(a, b, rounding);
        if (!tapped)
            return false;
        if (ready)
            Play();
        else if (!note.empty())
            Toast(note, 1);
        return !ready && note.empty();
    }

    // Importar ISO, under the games: the disc image unpacked into its game's folder (launcher_iso.cpp),
    // its progress while it runs. The same game already there is replaced once the new one is whole.
    float IsoCardHeight() { return Dp(16) + Dp(46) + Dp(16); }

    void IsoCard(Grid& grid)
    {
        const float height = IsoCardHeight(), width = grid.CellWidth(grid.columns);
        const ImVec2 a = grid.Place(height, grid.columns);
        Card(a, a + ImVec2(width, height));
        if (g.importing)
        {
            const IsoStatus status = IsoImportStatus();
            const float share = status.total ? std::clamp(float(double(status.done) / double(status.total)), 0.f, 1.f) : 0;
            const char* label = "Cancelar";
            const float button = ButtonWidth(label, true);
            const float left = a.x + Dp(18), right = a.x + width - Dp(16) - button - Dp(18);
            const float top = a.y + (height - FontSize(kBody) - Dp(18)) / 2;
            Text(kBody, ImVec2(left, top), White(0.92f), Trf("Importando… {} %", int(share * 100)), right - left);
            const ImVec2 pa(left, top + FontSize(kBody) + Dp(12)), pb(right, top + FontSize(kBody) + Dp(18));
            DrawList()->AddRectFilled(pa, pb, White(0.14f), Dp(3));
            if (share > 0)
                DrawList()->AddRectFilled(pa, ImVec2(pa.x + (pb.x - pa.x) * share, pb.y), Accent(0.95f), Dp(3));
            const Icon cross = Icon::Cross;
            if (Button("##isocancel", ImVec2(a.x + width - Dp(16) - button, a.y + Dp(16)), button, label, &cross, White(0.12f),
                    !status.cancelling))
                IsoImportCancel();
            return;
        }
        const char* label = "Importar ISO";
        const float button = ButtonWidth(label, true);
        Text(kBody, ImVec2(a.x + Dp(18), a.y + (height - FontSize(kBody)) / 2), White(0.85f), "Disco del juego", width - button - Dp(48));
        const ImVec2 at(a.x + width - Dp(16) - button, a.y + Dp(16));
        const Icon import = Icon::Import;
        if (Button("##iso", at, button, label, &import, Accent(0.85f)))
            RequestIsoImport();
    }

    bool GameInFolder(int) { return g.game != 0; }

    // The game's files, not its saves.
    void DeleteGame(int game)
    {
        if (!GameDelete(game))
        {
            Toast("No se pudo borrar el juego", 2);
            return;
        }
        ScanGame();
        BuildNotices();
        Toast("Juego borrado");
    }

    // Borrar juego: a button for each game that is there, each asking again.
    void DeleteCard(Grid& grid)
    {
        const float height = IsoCardHeight(), width = grid.CellWidth(grid.columns);
        const ImVec2 a = grid.Place(height, grid.columns);
        Card(a, a + ImVec2(width, height));
        float right = a.x + width - Dp(16);
        const struct { int game; const char* title; } games[] = {{kThisGame, game::Title()}};
        for (const auto& game : games)
        {
            if (!GameInFolder(game.game))
                continue;
            const float button = ConfirmWidth(game.title);
            if (ConfirmButton(game.game == 1 ? "deletegame1" : "deletegame2", ImVec2(right - button, a.y + Dp(16)), button, game.title, Icon::Trash, true))
                DeleteGame(game.game);
            right -= button + Dp(10);
        }
        Text(kBody, ImVec2(a.x + Dp(18), a.y + (height - FontSize(kBody)) / 2), White(0.85f), "Borrar juego", right - a.x - Dp(18));
    }

    // Each frame while Importar ISO runs: once it ends, the game is looked for again and the result told.
    void PollImport()
    {
        if (!g.importing)
            return;
        const IsoStatus status = IsoImportStatus();
        if (status.running)
            return;
        g.importing = false;
        ScanGame();
        BuildNotices();
        if (status.error.empty())
        {
            Toast("Juego importado");
            return;
        }
        if (status.error == "cancel")
        {
            Toast("Importación cancelada", 1);
            return;
        }
        static const char* const reasons[][2] = {
            {"open", "no se pudo abrir el archivo"},
            {"read", "error al leer la ISO"},
            {"write", "no se pudo escribir en el almacenamiento"},
            {"move", "no se pudo colocar la carpeta del juego"},
        };
        // The wrong file gets the panel with what the ISO must be, not a toast.
        g.isoError = status.error == "version" ? "Esta ISO es de otra versión del juego: importa el disco con el que se hizo el port, sin actualizaciones"
            : status.error == "game" ? "Esta ISO no es del juego de este port"
            : status.error == "disc" ? "Este archivo no es una ISO de Xbox 360" : nullptr;
        if (g.isoError)
        {
            g.isoErrorStart = g.clock;
            return;
        }
        std::string reason = status.error;
        for (const auto& known : reasons)
        {
            if (status.error == known[0])
                reason = Tr(known[1]);
        }
        if (status.error == "space")
            reason = Trf("hacen falta {} GB libres", Decimal(status.needed / (1024.0 * 1024 * 1024), 1));
        Toast(Trf("No se pudo importar la ISO: {}", reason), 2);
    }

    // The game's tile.
    void GameCell(Grid& grid, float height, const char* id, const char* title, Font font, int game)
    {
        const bool found = g.game == game;
        const bool missing = g.game == 0;
        const bool ok = g.xexOk;
        const Notice* block = Blocking();
        const std::string status(Tr(g.importing ? "Importando…" : !found ? "No encontrado" : !ok ? "No compatible"
            : block ? "No disponible" : "Listo"));
        // Without the game, a tap opens the file picker for its ISO.
        const std::string note = g.importing ? std::string(Tr("Espera a que termine la importación"))
            : missing ? std::string() : block ? block->text : status;
        const ImVec2 a = grid.Place(height, grid.columns);
        if (GameTile(id, a, a + ImVec2(grid.CellWidth(grid.columns), height), title, font, game, found && ok && !block && !g.importing, found, status, note))
            RequestIsoImport();
    }

    // Juego: the game's tile, Importar ISO and Borrar juego.
    void GamesPage(Grid& grid)
    {
        const float width = grid.CellWidth(grid.columns);
        // The tile fills the page above Importar ISO.
        const bool deletable = !g.importing && GameInFolder(kThisGame);
        const float cards = IsoCardHeight() + (deletable ? IsoCardHeight() + grid.gap : 0);
        const float height = std::max(Dp(180), g.viewHeight - cards - grid.gap - Dp(4));
        const char* const title = game::Title();
        const Font font = Measure(kHuge, title).x <= width - 2 * Dp(22) ? kHuge : kTitle;
        GameCell(grid, height, "##game", title, font, kThisGame);
        IsoCard(grid);
        if (deletable)
            DeleteCard(grid);
    }

    const char* PageTitle(Page page)
    {
        switch (page)
        {
        case Page::Saves: return "Partidas";
#if XPORT_TITLE_ID == 0x4D5308AB
        case Page::Gpu: return "Gráficos y GPU";
#else
        case Page::Gpu: return "GPU y drivers";
#endif
        case Page::Controls: return "Controles";
        case Page::System: return "Sistema";
        case Page::Credits: return "Créditos";
        case Page::Crash: return "Informe de error";
        case Page::Games: return "Juego";
        case Page::Patches: return "Parches";
        case Page::Graphics: return "Gráficos";
        default: return "";
        }
    }

    // Touch scrolling of the page (inside its child window): drag, fling, and smooth scrolls.
    void Scroll(ImVec2 a, ImVec2 b)
    {
        Scroller& s = g.scroll;
        const ImGuiIO& io = ImGui::GetIO();
        const bool inside = ImRect(a, b).Contains(io.MousePos) && !g.noticesOpen;
        if (io.MouseClicked[0])
        {
            s.armed = inside;
            s.dragging = false;
            s.stopped = inside && std::fabs(s.velocity) > Dp(150);
            s.velocity = 0;
            s.target = -1;
        }
        const float max = ImGui::GetScrollMaxY();
        float y = ImGui::GetScrollY();
        if (s.armed && io.MouseDown[0])
        {
            if (!s.dragging && io.MouseDragMaxDistanceSqr[0] > Dp(10) * Dp(10))
                s.dragging = true;
            if (s.dragging)
            {
                y -= io.MouseDelta.y;
                s.velocity = ImLerp(s.velocity, -io.MouseDelta.y / std::max(g.dt, 1e-3f), 0.35f);
            }
        }
        else
        {
            s.armed = false;
            if (s.target >= 0)
            {
                y = ImLerp(y, std::min(s.target, max), 1 - std::exp(-12 * g.dt));
                if (std::fabs(y - std::min(s.target, max)) < 0.5f || g.clock - s.targetStart > 0.8f)
                    s.target = -1;
            }
            else if (std::fabs(s.velocity) > Dp(20))
            {
                y += s.velocity * g.dt;
                s.velocity *= std::exp(-4.f * g.dt);
                if (y <= 0 || y >= max)
                    s.velocity = 0;
            }
            else
            {
                s.velocity = 0;
            }
        }
        y = std::clamp(y, 0.f, std::max(max, 0.f));
        if (y != ImGui::GetScrollY())
            ImGui::SetScrollY(y);
    }

    void PageBody(ImVec2 a, ImVec2 b, float slide)
    {
        if (g.resetScroll)
        {
            ImGui::SetNextWindowScroll(ImVec2(0, 0));
            g.resetScroll = false;
        }
        ImGui::SetCursorScreenPos(a);
        ImGui::BeginChild("##page", b - a, ImGuiChildFlags_None,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground);
        Scroll(a, b);
        g.viewHeight = b.y - a.y;
        Grid grid;
        grid.origin = ImGui::GetCursorScreenPos() + ImVec2(0, slide);
        grid.width = b.x - a.x;
        grid.gap = Dp(12);
        grid.columns = grid.width >= Dp(620) ? 2 : 1;
        if (g.page == Page::Credits)
            grid.columns = std::clamp(int(grid.width / Dp(250)), 1, 4);
        switch (g.page)
        {
        case Page::Saves: SavesPage(grid); break;
        case Page::Gpu: GpuPage(grid); break;
        case Page::Controls: ControlsPage(grid); break;
        case Page::System: SystemPage(grid); break;
        case Page::Credits: CreditsPage(grid); break;
        case Page::Crash: CrashPage(grid); break;
        case Page::Games: GamesPage(grid); break;
        case Page::Patches: PatchesPage(grid); break;
        case Page::Graphics: GraphicsPage(grid); break;
        default: break;
        }
        const float height = grid.End();
        ImGui::SetCursorScreenPos(grid.origin + ImVec2(0, std::max(0.f, height - grid.gap)));
        ImGui::Dummy(ImVec2(1, Dp(4)));
        ImGui::EndChild();
    }

    // ---------- home ----------

    // Jugar, always as it is when the game can start (the user's choice, 0.11.3D: no lock, no "No
    // disponible"); what blocks it is in Avisos and on the game's tile in Elegir juego.
    void PlayTile(ImVec2 a, ImVec2 b)
    {
        bool held = false;
        const bool tapped = Hit("##play", a, b, &held);
        const float rounding = Dp(26);
        Glass(a, b, rounding, true, held);
        const float pad = Dp(22), width = b.x - a.x;
        const float radius = std::clamp((b.y - a.y) * 0.17f, Dp(24), Dp(40));
        const ImVec2 center = a + ImVec2(pad + radius, pad + radius);
        PlayButton(center, radius, true, false);
        // Only its name, no lines under it (the user's choice).
        Text(kHuge, ImVec2(a.x + pad, b.y - pad - FontSize(kHuge)), White(1), "Jugar", width - 2 * pad);
        FocusRing(a, b, rounding);
        if (tapped)
            Go(Page::Games);
    }

    void Tile(const char* id, ImVec2 a, ImVec2 b, Icon icon, const char* title, Page page, int alert)
    {
        bool held = false;
        const bool tapped = Hit(id, a, b, &held);
        const float rounding = Dp(22), pad = Dp(16), width = b.x - a.x;
        Glass(a, b, rounding, false, held);
        const float radius = std::clamp((b.y - a.y) * 0.16f, Dp(18), Dp(24));
        const ImVec2 center = a + ImVec2(pad + radius, pad + radius);
        DrawList()->AddCircleFilled(center, radius, Accent(0.30f));
        DrawIcon(icon, center, radius * 1.1f, White(1));
        if (alert >= 1)
            DrawList()->AddCircleFilled(ImVec2(b.x - pad - Dp(5), a.y + pad + Dp(5)), Dp(6), Level(alert, 1));
        // Only the title, at the bottom (no secondary line: the user's choice). One too long for a
        // narrow tile (GPU y drivers on the Redmi) takes the body font.
        const Font font = Measure(kTitle, title).x <= width - 2 * pad ? kTitle : kBody;
        Text(font, ImVec2(a.x + pad, b.y - pad - FontSize(font)), White(1), title, width - 2 * pad);
        FocusRing(a, b, rounding);
        if (tapped)
            Go(page);
    }

    void Home(ImVec2 a, ImVec2 b)
    {
        const float gap = Dp(12), width = b.x - a.x, height = b.y - a.y;
        struct Entry
        {
            const char* id;
            Icon icon;
            const char* title;
            Page page;
            int alert;
        };
        int gpuAlert = -1, patchAlert = -1, systemAlert = -1;
        for (const Notice& notice : g.notices)
        {
            int& alert = notice.page == Page::Gpu ? gpuAlert : notice.page == Page::Patches ? patchAlert : systemAlert;
            alert = std::max(alert, notice.level);
        }
        // Parches where Juego was: Jugar already opens the game's page. Parches hidden: Gráficos there.
        const Entry entries[] = {
            kShowPatches ? Entry{"##patches", Icon::Bolt, "Parches", Page::Patches, patchAlert}
                         : Entry{"##graphics", Icon::Graphics, "Gráficos", Page::Graphics, -1},
            {"##saves", Icon::Saves, "Partidas", Page::Saves, -1},
#if XPORT_TITLE_ID == 0x4D5308AB
            {"##gpu", Icon::Graphics, "Gráficos y GPU", Page::Gpu, gpuAlert},
#else
            {"##gpu", Icon::Gpu, "GPU y drivers", Page::Gpu, gpuAlert},
#endif
            {"##controls", Icon::Controls, "Controles", Page::Controls, -1},
            {"##system", Icon::System, "Sistema", Page::System, systemAlert},
            {"##credits", Icon::Credits, "Créditos", Page::Credits, -1},
        };
        if (width >= height)
        {
            // Jugar takes two of five columns, the pages a 3x2 grid beside it.
            const float cell = (width - 4 * gap) / 5, tile = (height - gap) / 2;
            PlayTile(a, ImVec2(a.x + 2 * cell + gap, b.y));
            for (int i = 0; i < 6; ++i)
            {
                const ImVec2 at(a.x + (2 + i % 3) * (cell + gap), a.y + (i / 3) * (tile + gap));
                const Entry& e = entries[i];
                Tile(e.id, at, at + ImVec2(cell, tile), e.icon, e.title, e.page, e.alert);
            }
        }
        else
        {
            const float play = std::min(height * 0.3f, Dp(230));
            PlayTile(a, ImVec2(b.x, a.y + play));
            const float cell = (width - gap) / 2, tile = (height - play - 3 * gap) / 3;
            for (int i = 0; i < 6; ++i)
            {
                const ImVec2 at(a.x + (i % 2) * (cell + gap), a.y + play + gap + (i / 2) * (tile + gap));
                const Entry& e = entries[i];
                Tile(e.id, at, at + ImVec2(cell, tile), e.icon, e.title, e.page, e.alert);
            }
        }
    }

    // ---------- the bar, notices and toasts ----------

    void TopBar(ImVec2 a, float width)
    {
        const float height = Dp(46);
        float left = a.x, right = a.x + width;
        // The bell: the notices.
        {
            const ImVec2 ba(right - height, a.y), bb(right, a.y + height);
            bool held = false;
            const bool tapped = Hit("##bell", ba, bb, &held);
            Glass(ba, bb, height / 2, false, held);
            DrawIcon(Icon::Bell, (ba + bb) * 0.5f, Dp(22), White(1));
            if (!g.notices.empty())
            {
                const ImVec2 c(bb.x - Dp(9), ba.y + Dp(9));
                DrawList()->AddCircleFilled(c, Dp(10), Level(WorstNotice(), 1));
                TextCentered(kSmall, c, White(1), std::to_string(g.notices.size()));
            }
            FocusRing(ba, bb, height / 2);
            if (tapped)
                g.noticesOpen = true;
            right -= height + Dp(10);
        }
        // The version and the GPU, when there is room.
        const auto chip = [&](const char* id, const std::string& text, const Icon* icon, Page page)
        {
            const float w = Measure(kSmall, text).x + Dp(32) + (icon ? Dp(26) : 0);
            if (right - w < left + Dp(260))
                return;
            const ImVec2 ca(right - w, a.y), cb(right, a.y + height);
            bool held = false;
            const bool tapped = Hit(id, ca, cb, &held);
            Glass(ca, cb, height / 2, false, held);
            float x = ca.x + Dp(16);
            if (icon)
            {
                DrawIcon(*icon, ImVec2(x + Dp(10), a.y + height / 2), Dp(20), White(0.95f));
                x += Dp(26);
            }
            Text(kSmall, ImVec2(x, a.y + (height - FontSize(kSmall)) / 2), White(0.92f), text);
            FocusRing(ca, cb, height / 2);
            if (tapped)
                Go(page);
            right -= w + Dp(10);
        };
        chip("##version", "v" + GetPlatform().version, nullptr, Page::System);
        const Icon gpu = Icon::Gpu;
        chip("##gpuchip", GpuName(), &gpu, Page::Gpu);
        // Back and the title.
        if (g.page != Page::Home)
        {
            const ImVec2 ba(left, a.y), bb(left + height, a.y + height);
            bool held = false;
            const bool tapped = Hit("##back", ba, bb, &held);
            Glass(ba, bb, height / 2, false, held);
            DrawIcon(Icon::Back, (ba + bb) * 0.5f, Dp(22), White(1));
            FocusRing(ba, bb, height / 2);
            if (tapped)
                Go(Page::Home);
            left += height + Dp(10);
        }
        // The page's title; the home page has none (the user's choice: the game's name was there).
        if (g.page == Page::Home)
            return;
        const char* title = PageTitle(g.page);
        const float w = std::min(Measure(kTitle, title).x + Dp(40), right - left);
        Glass(ImVec2(left, a.y), ImVec2(left + w, a.y + height), height / 2);
        Text(kTitle, ImVec2(left + Dp(20), a.y + (height - FontSize(kTitle)) / 2), White(1), title, w - Dp(40));
    }

    void NoticesOverlay(float screenWidth, float screenHeight, float margin, float top)
    {
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(screenWidth, screenHeight));
        ImGui::SetNextWindowFocus();
        ImGui::Begin("##notices", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse);
        ImDrawList* dl = DrawList();
        dl->AddRectFilled(ImVec2(0, 0), ImVec2(screenWidth, screenHeight), Rgba(0, 0, 0, 0.5f));
        const float width = std::min(Dp(580), screenWidth - 2 * margin);
        const ImVec2 a((screenWidth - width) / 2, top);
        const float textWidth = width - Dp(18) - Dp(36) - Dp(18);
        float height = Dp(18) + FontSize(kTitle) + Dp(16);
        std::vector<float> rows;
        for (const Notice& notice : g.notices)
        {
            rows.push_back(std::max(Dp(60), Measure(kBody, notice.text, textWidth).y + Dp(28)));
            height += rows.back() + Dp(8);
        }
        if (g.notices.empty())
            height += Dp(56);
        height = std::min(height + Dp(10), screenHeight - top - margin);
        const ImVec2 b = a + ImVec2(width, height);
        Glass(a, b, Dp(24));
        Text(kTitle, a + ImVec2(Dp(20), Dp(18)), White(1), "Avisos");
        bool close = false;
        {
            const float size = Dp(40);
            const ImVec2 ca(b.x - Dp(14) - size, a.y + Dp(14)), cb = ca + ImVec2(size, size);
            bool held = false;
            close |= Hit("##close", ca, cb, &held);
            dl->AddCircleFilled((ca + cb) * 0.5f, size / 2, White(held ? 0.22f : 0.10f));
            DrawIcon(Icon::Cross, (ca + cb) * 0.5f, Dp(20), White(1));
            FocusRing(ca, cb, size / 2);
        }
        float y = a.y + Dp(18) + FontSize(kTitle) + Dp(16);
        ImGui::PushClipRect(a, b, true);
        if (g.notices.empty())
            Text(kBody, ImVec2(a.x + Dp(20), y + Dp(14)), White(0.7f), "No hay avisos");
        for (size_t i = 0; i < g.notices.size(); ++i)
        {
            const Notice& notice = g.notices[i];
            const ImVec2 ra(a.x + Dp(12), y), rb(b.x - Dp(12), y + rows[i]);
            ImGui::PushID(int(i));
            bool held = false;
            const bool tapped = Hit("##notice", ra, rb, &held);
            ImGui::PopID();
            dl->AddRectFilled(ra, rb, Level(notice.level, held ? 0.32f : 0.18f), Dp(16));
            DrawIcon(notice.level == 0 ? Icon::Info : Icon::Warning, ImVec2(ra.x + Dp(24), (ra.y + rb.y) / 2), Dp(22), Level(notice.level, 1));
            const float textHeight = Measure(kBody, notice.text, textWidth).y;
            TextWrapped(kBody, ImVec2(ra.x + Dp(48), (ra.y + rb.y - textHeight) / 2), White(0.95f), notice.text, textWidth);
            FocusRing(ra, rb, Dp(16));
            if (tapped)
            {
                close = true;
                if (notice.page != Page::Home)
                    Go(notice.page);
            }
            y += rows[i] + Dp(8);
        }
        ImGui::PopClipRect();
        // The panel itself takes taps; one outside it closes.
        Hit("##panel", a, b);
        if (Hit("##outside", ImVec2(0, 0), ImVec2(screenWidth, screenHeight)))
            close = true;
        ImGui::End();
        if (close)
            g.noticesOpen = false;
    }

    // The first open without the game (once: launcher.cfg's welcome_shown): a glass panel over the
    // blurred home (AddBackdropBlur) with what the ISO must be, in tiles, and Importar ISO. Ahora no,
    // back or a tap outside close it.
    // What the ISO must be, over the blurred page: Importa tu ISO on the first open without a game, or
    // title and sentence of a file Importar ISO refused.
    void IsoOverlay(float screenWidth, float screenHeight, float margin, const char* title, const char* requirement, float start, bool error)
    {
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(screenWidth, screenHeight));
        ImGui::SetNextWindowFocus();
        ImGui::Begin("##welcome", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse);
        ImDrawList* dl = DrawList();
        AddBackdropBlur(dl);
        const float appear = std::clamp((g.clock - start) / 0.3f, 0.f, 1.f), ease = 1 - (1 - appear) * (1 - appear);
        g.fade = ease;
        dl->AddRectFilled(ImVec2(0, 0), ImVec2(screenWidth, screenHeight), Rgba(0, 0, 0, 0.30f));

        const float pad = Dp(22), gap = Dp(10), icon = Dp(26);
        const float width = std::min(Dp(640), screenWidth - 2 * margin), inner = width - 2 * pad;
        const float sentence = Measure(kBody, requirement, inner).y;
        const float fixed = pad + 2 * icon + Dp(14) + sentence + Dp(16) + Dp(18) + Dp(46) + pad;
        const float cell = std::clamp(screenHeight - 2 * margin - fixed, Dp(64), Dp(104));
        const float height = fixed + cell;
        const ImVec2 a((screenWidth - width) / 2, std::max(margin, (screenHeight - height) / 2) + Dp(14) * (1 - ease)), b = a + ImVec2(width, height);
        Glass(a, b, Dp(26));

        // The title beside its icon, the requirement under them.
        const ImVec2 center = a + ImVec2(pad + icon, pad + icon);
        dl->AddCircleFilled(center, icon, error ? Rgba(220, 60, 60, 0.9f) : Accent(0.85f));
        DrawIcon(error ? Icon::Warning : Icon::Import, center, Dp(28), White(1));
        Text(kTitle, ImVec2(center.x + icon + Dp(14), center.y - FontSize(kTitle) / 2), White(1), title, b.x - pad - center.x - icon - Dp(14));
        float y = a.y + pad + 2 * icon + Dp(14);
        TextWrapped(kBody, ImVec2(a.x + pad, y), White(0.85f), requirement, inner);
        y += sentence + Dp(16);

        // The requirements as tiles: the game, the console, the region.
        struct Need
        {
            Icon icon;
            const char* label;
        };
        const Need needs[] = {{Icon::Play, game::Title()}, {Icon::Console, "Xbox 360"}, {Icon::Check, "Versión compatible"}};
        const float tile = (inner - gap * (std::size(needs) - 1)) / std::size(needs);
        for (size_t i = 0; i < std::size(needs); ++i)
        {
            const ImVec2 ta(a.x + pad + i * (tile + gap), y), tb = ta + ImVec2(tile, cell);
            Glass(ta, tb, Dp(18));
            const float radius = std::clamp(cell * 0.2f, Dp(14), Dp(18));
            const ImVec2 c = ta + ImVec2(Dp(14) + radius, Dp(14) + radius);
            dl->AddCircleFilled(c, radius, Accent(0.30f));
            DrawIcon(needs[i].icon, c, radius * 1.1f, White(1));
            const Font font = Measure(kBody, needs[i].label).x <= tile - Dp(28) ? kBody : kSmall;
            Text(font, ImVec2(ta.x + Dp(14), tb.y - Dp(12) - FontSize(font)), White(1), needs[i].label, tile - Dp(28));
        }
        y += cell + Dp(18);

        // Importar ISO, and Ahora no (Cerrar after an error) to its left.
        bool close = false;
        const Icon import = Icon::Import;
        const char* const later = error ? "Cerrar" : "Ahora no";
        const float importWidth = ButtonWidth("Importar ISO", true), laterWidth = ButtonWidth(later, false);
        if (Button("##welcomeimport", ImVec2(b.x - pad - importWidth, y), importWidth, "Importar ISO", &import, Accent(0.85f)))
        {
            close = true;
            RequestIsoImport();
        }
        close |= Button("##welcomelater", ImVec2(b.x - pad - importWidth - gap - laterWidth, y), laterWidth, later, nullptr, White(0.12f));
        // The panel itself takes taps; one outside it closes.
        Hit("##welcomepanel", a, b);
        if (Hit("##welcomeoutside", ImVec2(0, 0), ImVec2(screenWidth, screenHeight)))
            close = true;
        g.fade = 1;
        ImGui::End();
        if (close)
        {
            g.welcome = false;
            g.isoError = nullptr;
        }
    }

    void DrawToasts(float screenWidth, float top)
    {
        g.drawList = ImGui::GetForegroundDrawList();
        float y = top;
        for (auto it = g.toasts.begin(); it != g.toasts.end();)
        {
            const float life = it->level >= 2 ? 5.f : 3.2f, age = g.clock - it->start;
            if (age > life)
            {
                it = g.toasts.erase(it);
                continue;
            }
            g.fade = std::min({1.f, age / 0.15f, (life - age) / 0.3f});
            const float maxWidth = std::min(Dp(640), screenWidth - Dp(48));
            const float textWidth = std::min(Measure(kBody, it->text).x, maxWidth - Dp(68));
            const float textHeight = Measure(kBody, it->text, textWidth + 1).y;
            const float width = textWidth + Dp(68), height = std::max(Dp(50), textHeight + Dp(24));
            const ImVec2 a((screenWidth - width) / 2, y), b = a + ImVec2(width, height);
            Glass(a, b, std::min(height / 2, Dp(25)), false, false, Level(it->level, 0.28f));
            DrawIcon(it->level == 0 ? Icon::Check : it->level == 1 ? Icon::Info : Icon::Warning, ImVec2(a.x + Dp(28), (a.y + b.y) / 2), Dp(20),
                it->level == 0 ? White(1) : Level(it->level, 1));
            TextWrapped(kBody, ImVec2(a.x + Dp(48), (a.y + b.y - textHeight) / 2), White(1), it->text, textWidth + 1);
            y += height + Dp(8);
            ++it;
        }
        g.fade = 1;
        g.drawList = nullptr;
    }

    void DrawBackground(float width, float height)
    {
        ImDrawList* dl = ImGui::GetBackgroundDrawList();
        if (g.background.id)
        {
            const float scale = std::max(width / g.background.width, height / g.background.height);
            g.coverSize = ImVec2(g.background.width * scale, g.background.height * scale);
            g.coverOrigin = (ImVec2(width, height) - g.coverSize) * 0.5f;
            dl->AddImage(TextureOf(g.background), g.coverOrigin, g.coverOrigin + g.coverSize);
        }
        else
        {
            g.coverOrigin = ImVec2(0, 0);
            g.coverSize = ImVec2(width, height);
            dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(width, height), Accent(0.5f), Tint(1), Tint(1), Accent(0.25f));
        }
        // Darker toward the bottom, where the text sits.
        dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(width, height), Rgba(0, 0, 0, 0.10f), Rgba(0, 0, 0, 0.10f),
            Rgba(0, 0, 0, 0.42f), Rgba(0, 0, 0, 0.42f));
    }

#if XPORT_TITLE_ID == 0x4D530919
    // ---------- Preparar el juego (AssetForge) ----------

    // The remarks under the bar, one every kRemarkSeconds. A slow storage (eMMC, slow writes, or a
    // long wait) gets the teasing ones, the user's idea (2026-12-06); {} is the measured MB/s.
    constexpr float kRemarkSeconds = 7;
    constexpr const char* kSlowRemarks[] = {
        "¿Tienes un eMMC 5.1 o qué? Esto va a pedales.",
        "Tu almacenamiento escribe a {} MB/s. El lector de DVD de la Xbox 360 se está partiendo de risa.",
        "Ve a por un café. Y a por otro. Y si eso, haz la compra.",
        "Ni el Jefe Maestro pasó tanto tiempo en criogenización.",
        "Esto lo copiabas más rápido a mano en disquetes.",
        "Tranquilo, solo se hace una vez. Una vez muy larga.",
        "Tu móvil lo está dando todo. Su todo no es mucho, pero lo intenta.",
        "Esta memoria tiene la prisa de un Grunt dormido.",
        "Si esto fuera una partida, ya te habrían echado por inactividad.",
    };
    constexpr const char* kRemarks[] = {
        "Convirtiendo las texturas al formato de tu GPU. Solo se hace una vez.",
        "Después de esto, menos tirones al llegar a zonas nuevas.",
        "Puliendo el visor del Jefe Maestro…",
        "Calentando el motor del Warthog…",
        "Contando Grunts… salen muchos.",
        "Tu almacenamiento va fino. Esto no tarda nada.",
    };

    // Each frame while Jugar prepares the game: once AssetForge ends well the game starts; if it
    // did not, the next Jugar of this launcher plays without it (the game converts as it plays).

    void PollPrepare()
    {
        if (!g.preparing)
            return;
        const PrepareStatus status = PrepareStatusGet();
        if (status.running)
            return;
        g.preparing = false;
        if (status.error.empty())
        {
            Toast("Juego preparado");
            Play();
            return;
        }
        g.prepareSkipped = true;
        if (status.error == "cancel")
        {
            Toast("Preparación cancelada: Jugar entra sin preparar (se hará la próxima vez)", 1);
            return;
        }
        if (status.error == "space")
        {
            Toast(Trf("No hay espacio: AssetForge necesita {} GB libres. Jugar entra sin preparar", status.needed >> 30), 2);
            return;
        }
        if (status.error == "write")
        {
            Toast("AssetForge no pudo escribir la caché (¿sin espacio?). Jugar entra sin preparar", 2);
            return;
        }
        if (status.error == "start" || status.error == "tool")
        {
            Toast("No se pudo iniciar AssetForge. Jugar entra sin preparar", 2);
            return;
        }
        Toast(Trf("AssetForge falló (código {}, mira assetforge.log). Jugar entra sin preparar", status.code), 2);
    }

    // Preparando el juego, over the blurred page: what it is doing, the bar, the time left, a
    // remark that changes every few seconds, the storage it measured and Cancelar.
    void PrepareOverlay(float screenWidth, float screenHeight, float margin)
    {
        const PrepareStatus status = PrepareStatusGet();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(screenWidth, screenHeight));
        ImGui::SetNextWindowFocus();
        ImGui::Begin("##prepare", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse);
        ImDrawList* dl = DrawList();
        AddBackdropBlur(dl);
        const float appear = std::clamp((g.clock - g.prepareStart) / 0.3f, 0.f, 1.f), ease = 1 - (1 - appear) * (1 - appear);
        g.fade = ease;
        dl->AddRectFilled(ImVec2(0, 0), ImVec2(screenWidth, screenHeight), Rgba(0, 0, 0, 0.35f));

        // Progress and the time left (from the rate since the first textures were counted).
        const bool textures = status.phase == "texturas" && status.total;
        const float share = textures ? std::clamp(float(double(status.done) / double(status.total)), 0.f, 1.f) : 0;
        if (textures && status.done && g.texturesStart < 0)
        {
            g.texturesStart = g.clock;
            g.texturesFirst = status.done;
        }
        double left = -1;
        if (g.texturesStart >= 0 && g.clock - g.texturesStart > 5 && status.done > g.texturesFirst)
        {
            const double rate = double(status.done - g.texturesFirst) / double(g.clock - g.texturesStart);
            left = double(status.total - std::min(status.done, status.total)) / rate;
        }
        const bool slow = status.slow || left > 30 * 60;

        const float pad = Dp(22), icon = Dp(26), bar = Dp(8);
        const float width = std::min(Dp(640), screenWidth - 2 * margin), inner = width - 2 * pad;
        const float remarkHeight = 2 * FontSize(kBody) + Dp(8);
        const float height = pad + 2 * icon + Dp(14) + FontSize(kBody) + Dp(14) + bar + Dp(10) + FontSize(kSmall) + Dp(18) + remarkHeight +
            Dp(18) + Dp(46) + pad;
        const ImVec2 a((screenWidth - width) / 2, std::max(margin, (screenHeight - height) / 2) + Dp(14) * (1 - ease)), b = a + ImVec2(width, height);
        Glass(a, b, Dp(26));

        // The title beside its icon.
        const ImVec2 center = a + ImVec2(pad + icon, pad + icon);
        dl->AddCircleFilled(center, icon, Accent(0.85f));
        DrawIcon(Icon::Bolt, center, Dp(28), White(1));
        Text(kTitle, ImVec2(center.x + icon + Dp(14), center.y - FontSize(kTitle) / 2), White(1), "Preparando el juego",
            b.x - pad - center.x - icon - Dp(14));
        float y = a.y + pad + 2 * icon + Dp(14);

        // What it is doing.
        const std::string doing = status.cancelling ? std::string(Tr("Cancelando…"))
            : status.phase == "medir"               ? std::string(Tr("Midiendo tu almacenamiento…"))
            : textures ? Trf("Convirtiendo texturas: {} de {}", status.done, status.total)
                       : std::string(Tr("Leyendo los mapas del juego…"));
        Text(kBody, ImVec2(a.x + pad, y), White(0.92f), doing, inner);
        y += FontSize(kBody) + Dp(14);

        // The bar; before the textures are counted a block runs along it.
        const ImVec2 pa(a.x + pad, y), pb(a.x + pad + inner, y + bar);
        dl->AddRectFilled(pa, pb, White(0.14f), bar / 2);
        if (textures)
        {
            if (share > 0)
                dl->AddRectFilled(pa, ImVec2(pa.x + inner * share, pb.y), Accent(0.95f), bar / 2);
        }
        else
        {
            const float run = std::fmod(g.clock - g.prepareStart, 1.4f) / 1.4f, block = inner * 0.22f;
            const float x0 = pa.x + (inner + block) * run - block;
            dl->AddRectFilled(ImVec2(std::max(pa.x, x0), pa.y), ImVec2(std::min(pb.x, x0 + block), pb.y), Accent(0.8f), bar / 2);
        }
        y += bar + Dp(10);

        // Percent, time left, bytes written.
        std::string line = textures ? fmt::format("{} %", int(share * 100)) : std::string();
        if (left >= 0)
        {
            line += line.empty() ? "" : "  ·  ";
            line += left < 60 ? std::string(Tr("menos de un minuto")) : Trf("quedan unos {} min", int(left / 60 + 0.5));
        }
        if (status.bytes)
        {
            line += line.empty() ? "" : "  ·  ";
            line += Trf("{} GB escritos", Decimal(double(status.bytes) / (1 << 30), 2));
        }
        Text(kSmall, ImVec2(a.x + pad, y), White(0.7f), line, inner);
        y += FontSize(kSmall) + Dp(18);

        // The remark, faded in and out; the first ones wait for the storage to be measured.
        if (status.phase != "medir")
        {
            float age = g.clock - g.remarkStart;
            if (age > kRemarkSeconds)
            {
                ++g.remark;
                g.remarkStart = g.clock;
                age = 0;
            }
            const char* remark = slow ? kSlowRemarks[g.remark % std::size(kSlowRemarks)] : kRemarks[g.remark % std::size(kRemarks)];
            const float alpha = std::clamp(std::min(age, kRemarkSeconds - age) / 0.4f, 0.f, 1.f);
            const std::string shown = Trf(remark, int(status.writeMBs + 0.5));
            TextWrapped(kBody, ImVec2(a.x + pad, y), White(0.95f * alpha), shown, inner);
        }
        y += remarkHeight + Dp(18);

        // The storage it measured, and Cancelar.
        const char* cancel = status.cancelling ? "Cancelando…" : "Cancelar";
        const float cancelWidth = ButtonWidth(cancel, true);
        std::string storage = std::string(Tr("Solo la primera vez"));
        if (status.writeMBs > 0)
            storage += fmt::format("  ·  {}{} MB/s", status.storage.empty() ? "" : status.storage + " ", int(status.writeMBs + 0.5));
        Text(kSmall, ImVec2(a.x + pad, y + (Dp(46) - FontSize(kSmall)) / 2), White(0.6f), storage, inner - cancelWidth - Dp(12));
        const Icon cross = Icon::Cross;
        if (Button("##preparecancel", ImVec2(b.x - pad - cancelWidth, y), cancelWidth, cancel, &cross, White(0.12f), !status.cancelling))
            PrepareCancel();
        // Every tap stays on the panel.
        Hit("##preparepanel", a, b);
        Hit("##prepareoutside", ImVec2(0, 0), ImVec2(screenWidth, screenHeight));
        g.fade = 1;
        ImGui::End();
    }
#endif
}

void UiInit()
{
    g.dp = std::max(1.f, GetPlatform().density);
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigDebugHighlightIdConflicts = false; // its tooltip would be ImGui's default window
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowPadding = ImVec2(0, 0);
    style.WindowBorderSize = 0;
    style.ChildBorderSize = 0;
    style.ItemSpacing = ImVec2(0, 0);
    style.ScrollbarSize = 0;
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0, 0, 0, 0);
    style.Colors[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    style.Colors[ImGuiCol_NavCursor] = ImVec4(0, 0, 0, 0);

    // Roboto at four sizes: Latin-1 (ñ, á, ·, ×, ©) and the punctuation block (…, —).
    g.fontData = ReadAsset("launcher/Roboto-Medium.ttf");
    static const ImWchar ranges[] = {0x0020, 0x00FF, 0x2010, 0x2027, 0};
    if (g.fontData.empty())
    {
        LOGN_ERROR("launcher: launcher/Roboto-Medium.ttf is missing from the APK; no text");
    }
    else
    {
        for (int i = 0; i < kFontCount; ++i)
        {
            ImFontConfig config;
            config.FontDataOwnedByAtlas = false;
            config.OversampleH = 1;
            config.OversampleV = 1;
            config.PixelSnapH = true;
            g.fonts[i] = io.Fonts->AddFontFromMemoryTTF(g.fontData.data(), int(g.fontData.size()), std::round(Dp(kFontDp[i])), &config, ranges);
        }
        io.FontDefault = g.fonts[kBody];
    }

    g.gpu = &ProbeSystemGpu();
    ProbeGl();
    g.adreno = UiAdreno();
    g.xclipse = UiXclipse();
    g.turnipPresent = access((GetPlatform().nativeLibDir + "/libvulkan_turnip.so").c_str(), R_OK) == 0;
    LoadConfig();
    g.ui = LanguageIndex(g.config.language);
    std::error_code ec;
    fs::create_directories(BackupDir(), ec);
    IsoImportCleanup();
    ScanGame();
    ScanSaves();
    ScanBackups();
    ScanDrivers();
    ScanPatches();
    BuildNotices();
    // Importa tu ISO, once: the first open without the game.
    g.welcome = g.game == 0 && !g.config.welcomeShown;
    if (g.welcome)
    {
        g.config.welcomeShown = true;
        SaveConfig();
    }
    LOGFN("launcher: {} GPU {}, game {} (default.xex {}{}), {} saves, {} backups, {} imported drivers",
        g.adreno ? "Adreno" : g.xclipse ? "Samsung Xclipse" : "Mali/other",
        GpuName(), GameLabel(), g.xex.empty() ? "missing" : g.xex, g.xexOk ? ", the port's build" : "", g.saves.size(), g.backups.size(),
        g.drivers.size());
}

void UiSetTextures(Texture background, Texture blurred)
{
    g.background = background;
    g.blurred = blurred;
}

void UiFrame(float width, float height, float dt)
{
    g.clock += dt;
    g.dt = dt;
    PollImport();
#if XPORT_TITLE_ID == 0x4D530919
    PollPrepare();
#endif
    DrawBackground(width, height);

    // Clear of the edges and of the camera hole (the same on both sides: the screen may turn).
    const float side = std::max({Dp(18), g.insets[0] + Dp(6), g.insets[2] + Dp(6)});
    const float top = std::max(Dp(16), g.insets[1] + Dp(6)), bottom = std::max(Dp(16), g.insets[3] + Dp(6));
    const ImVec2 a(side, top), b(width - side, height - bottom);

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(width, height));
    ImGui::Begin("##launcher", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBringToFrontOnFocus);
    TopBar(a, b.x - a.x);
    const float bar = Dp(46) + Dp(12);
    const float appear = g.pageStart < 0 ? 1 : std::clamp((g.clock - g.pageStart) / 0.2f, 0.f, 1.f);
    const float ease = 1 - (1 - appear) * (1 - appear);
    g.fade = ease;
    if (g.page == Page::Home)
        Home(a + ImVec2(0, bar + Dp(14) * (1 - ease)), b + ImVec2(0, Dp(14) * (1 - ease)));
    else
        PageBody(a + ImVec2(0, bar), b, Dp(14) * (1 - ease));
    g.fade = 1;
    ImGui::End();

#if XPORT_TITLE_ID == 0x4D530919
    if (g.preparing)
        PrepareOverlay(width, height, std::max(side, top));
    else
#endif
    if (g.isoError)
        IsoOverlay(width, height, std::max(side, top), "ISO no compatible", g.isoError, g.isoErrorStart, true);
    else if (g.welcome)
        IsoOverlay(width, height, std::max(side, top), "Importa tu ISO", "La ISO debe ser de Xbox 360, versión USA", 0, false);
    else if (g.noticesOpen)
        NoticesOverlay(width, height, side, a.y + bar);
    DrawToasts(width, a.y + bar);
}

void UiShutdown()
{
    SaveConfig();
    // The atlas points into fontData; ImGui::DestroyContext frees it after this.
    ImGui::GetIO().Fonts->Clear();
    g.fontData.clear();
    g.fontData.shrink_to_fit();
}

void UiBack()
{
#if XPORT_TITLE_ID == 0x4D530919
    // Only Cancelar stops the preparation (a stray back would throw minutes of work away).
    if (g.preparing)
    {
        Toast("Pulsa Cancelar para parar la preparación", 1);
        return;
    }
#endif
    if (g.welcome || g.isoError)
    {
        g.welcome = false;
        g.isoError = nullptr;
        return;
    }
    if (g.noticesOpen)
    {
        g.noticesOpen = false;
        return;
    }
    if (!g.confirm.empty())
    {
        g.confirm.clear();
        return;
    }
    if (g.page == Page::Crash)
    {
        Go(Page::System);
        return;
    }
    if (g.page != Page::Home)
    {
        Go(Page::Home);
        return;
    }
    if (g.importing)
    {
        Toast("Espera a que termine la importación", 1);
        return;
    }
    if (g.clock - g.backTime < 2)
    {
        SaveConfig();
        RequestExit();
        return;
    }
    g.backTime = g.clock;
    Toast("Pulsa atrás otra vez para salir");
}

void UiInputSource(bool touch)
{
    g.touch = touch;
}

void UiGamepad(const std::string& name)
{
    if (name == g.gamepad)
        return;
    if (!name.empty())
        Toast(Trf("Mando conectado: {}", name));
    else if (!g.gamepad.empty())
        Toast("Mando desconectado", 1);
    g.gamepad = name;
}

// MainActivity's answer: the driver's name, or why it failed (one of the codes below, else the
// system's message).
void UiDriverImported(const std::string& message, bool ok)
{
    ScanDrivers();
    BuildNotices();
    // MainActivity.installBundledDrivers unpacked or removed the APK's drivers: just the new list.
    if (ok && message == "bundled")
        return;
    if (ok)
    {
        Toast(Trf("Driver importado: {}", message));
        return;
    }
    if (message == "picker")
    {
        Toast("No hay un selector de archivos en este móvil", 2);
        return;
    }
    static const char* const reasons[][2] = {
        {"path", "ruta no válida en el zip"},
        {"size", "el zip es demasiado grande"},
        {"meta", "no tiene meta.json (no es un driver de AdrenoTools)"},
        {"library", "falta la librería del driver"},
        {"folder", "no se pudo crear la carpeta"},
        {"move", "no se pudo mover el driver"},
    };
    std::string reason = message;
    for (const auto& known : reasons)
    {
        if (message == known[0])
            reason = Tr(known[1]);
    }
    Toast(Trf("No se pudo importar el driver: {}", reason), 2);
}

// Patches.java's answer to Importar parche or to Activar / Desactivar / Borrar.
void UiPatchesChanged(const std::string& message, bool ok)
{
    g.patchBusy = false;
    ScanPatches();
    BuildNotices();
    if (message == "cancel")
        return;
    const size_t tab = message.find('\t');
    const std::string what = message.substr(0, tab), detail = tab == std::string::npos ? std::string() : message.substr(tab + 1);
    if (ok)
    {
        if (what == "import")
            Toast(Trf("Parche instalado: {}", detail));
        else if (what == "on")
            Toast(Trf("Parche activado: {}", detail));
        else if (what == "off")
            Toast(Trf("Parche desactivado: {}", detail));
        else if (what == "del")
            Toast(Trf("Parche borrado: {}", detail));
        if (g.patchRestart)
            Toast("Reinicia para aplicar el cambio", 1);
        LOGFN("launcher: patches: {} {}", what, detail);
        return;
    }
    if (detail == "picker")
    {
        Toast("No hay un selector de archivos en este móvil", 2);
        return;
    }
    static const char* const reasons[][2] = {
        {"zip", "el archivo no es un parche válido"},
        {"tamano", "el parche es demasiado grande"},
        {"integridad", "su contenido no coincide con el manifest (archivo dañado o cambiado)"},
        {"manifest", "manifest.json no es válido"},
        {"formato", "formato de parche no compatible"},
        {"paquete", "es para otro juego"},
        {"firma", "la firma no es válida"},
        {"sin_firma", "un parche con código o shaders debe ir firmado"},
        {"opciones", "lleva opciones no permitidas"},
        {"vacio", "no contiene nada"},
        {"abi", "necesita un APK más nuevo"},
        {"obsoleto", "el APK ya incluye esta versión o una más nueva"},
        {"gpu", "no es para esta GPU"},
        {"api", "necesita un Android más nuevo"},
        {"carpeta", "no se pudo guardar"},
        {"mover", "no se pudo guardar"},
        {"falta", "el parche ya no está"},
    };
    std::string reason = detail;
    for (const auto& known : reasons)
    {
        if (detail == known[0])
            reason = Tr(known[1]);
    }
    LOGFN_WARNING("launcher: patches: {}", message);
    Toast(Trf("Parche no aplicado: {}", reason), 2);
}

// MainActivity's answer to Importar ISO: the disc image's descriptor, or -1 and why.
void UiIsoPicked(int fd, const std::string& message)
{
    if (fd < 0)
    {
        Toast(message == "picker" ? std::string(Tr("No hay un selector de archivos en este móvil"))
            : Trf("No se pudo importar la ISO: {}", Tr("no se pudo abrir el archivo")), 2);
        return;
    }
    LOGFN("launcher: importing the disc image {}", message);
    if (!IsoImportStart(fd, XexHeadGame))
    {
        Toast("Ya hay una importación en curso", 1);
        return;
    }
    g.importing = true;
    if (g.page != Page::Games)
        Go(Page::Games);
}

void UiInsets(float left, float top, float right, float bottom)
{
    g.insets[0] = left;
    g.insets[1] = top;
    g.insets[2] = right;
    g.insets[3] = bottom;
}

bool UiAnimating()
{
    const bool appearing = (g.pageStart >= 0 && g.clock - g.pageStart < 0.25f) || (g.welcome && g.clock < 0.35f) ||
        (g.isoError && g.clock - g.isoErrorStart < 0.35f);
#if XPORT_TITLE_ID == 0x4D530919
    if (g.preparing)
        return true; // the bar, the time left and the remarks move
#endif
    return appearing || !g.toasts.empty() || g.scroll.dragging || g.scroll.velocity != 0 || g.scroll.target >= 0 ||
        g.check.running;
}

bool UiAdreno()
{
    // Qualcomm's kernel driver (KGSL) or a Qualcomm GPU behind Vulkan.
    static const bool adreno = access("/dev/kgsl-3d0", F_OK) == 0 || ProbeSystemGpu().vendor == 0x5143;
    return adreno;
}

bool UiXclipse()
{
    // 2026-12-08: no Qualcomm (KGSL) or Mali (kbase, /dev/mali0) kernel driver, and Samsung's SoC
    // (ro.soc.manufacturer, as MainActivity.isXclipse reads it through Build.SOC_MANUFACTURER) or a
    // Samsung GPU behind Vulkan (the stock driver says "Samsung Xclipse 940", vendor 0x144D).
    static const bool xclipse = [] {
        if (UiAdreno() || access("/dev/mali0", F_OK) == 0)
            return false;
#ifdef __ANDROID__
        char soc[PROP_VALUE_MAX] = {};
        if (__system_property_get("ro.soc.manufacturer", soc) > 0 && strcasecmp(soc, "Samsung") == 0)
            return true;
#endif
        const GpuProbe& gpu = ProbeSystemGpu();
        return gpu.vendor == 0x144D || gpu.device.find("Xclipse") != std::string::npos;
    }();
    return xclipse;
}
}
#endif
