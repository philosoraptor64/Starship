/* Star Fox 64 as an i64 game module (src/port/i64/n64_game.h).
 *
 * Built only with -DSTARSHIP_I64_MODULE=ON, which makes the game a shared
 * library that exports just the n64_game_* functions (CMakeLists.txt,
 * src/port/i64/exports.txt). i64 owns the app, SDL, the window, the audio
 * output and the network session; this file maps its calls onto the
 * stand-alone game's run (Game.cpp: Port_RunBegin / Port_RunFrame /
 * Port_RunEnd) and puts the module back to a clean slate after each run
 * (Reentry.cpp), so it can be started again in the same process. Same layout
 * as SpaghettiKart's and BattleShip's i64_module.cpp.
 *
 * Online runs use the host's game channel (SfNet_InitExternal): the session
 * host's save travels in the session blob (SfNet_SessionBlob), everyone
 * starts from boot with the same seed, Versus is online.
 *
 * ROM import: Torch (linked for the in-game extractor anyway) turns the
 * player's ROM into <data>/sf64.o2r with the recipe in the module's resources
 * (config.yml, assets/yaml/); starship.o2r, the port's own assets, ships there too
 * and is copied next to it.
 */
#if defined(STARSHIP_I64_MODULE)

#define N64_GAME_BUILDING_MODULE 1
#include <atomic>
#include "Snapshot.h"
#include "i64/n64_game.h"

#include "Reentry.h"
#include "sfnet_build_id.h"
#include "sf64_asset_recipe.h"

#include "Companion.h"
#include <sys/mman.h>
#include <spdlog/spdlog.h>
#include <spdlog/sinks/basic_file_sink.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

extern "C" {
#include "port/SfNet.h"
void Port_RunBegin(void);
extern "C" void GameEngine_PreloadAudio(void); /* Engine.cpp */
extern "C" void GameEngine_WaitPreloads(void); /* Engine.cpp */
int Port_RunFrame(void);
void Port_RunEnd(int fullShutdown);
void LUS_SetExternalWindow(void* sdlWindow, void** rendererCache);
void LUS_SetExternalPacing(bool hostPaced);
void GameEngine_SetOnePicturePerHostFrame(bool on);   // Engine.cpp
int GameEngine_HostFrameWithoutLogic(void);
extern "C" void Port_SetHidden(int hidden);   // Game.cpp
extern "C" int Port_IsHidden(void);
void LUS_SetExternalAudio(bool external);
/* Game audio goes to the host (Engine.cpp) */
extern void (*gPortHostAudioWrite)(const int16_t* stereo, uint32_t frames, uint32_t rate);
extern uint32_t (*gPortHostAudioBuffered)(uint32_t rate);
}

namespace {

const n64_game_rom kRoms[] = {
    { "09f0d105f476b00efa5303a3ebc42e60a7753b7a", "USA 1.1" },
};

extern "C" int gSfUnlockAll; /* src/engine/fox_save.c */

const n64_game_info kInfo = {
    N64_GAME_ABI_VERSION,
    "sf64-us",
    "Star Fox 64",
    kRoms,
    1,
    SFNET_BUILD_ID,
    4,  /* Versus: 4 pilots, any split over up to 4 devices */
    60,
    N64_GAME_INFO_CAN_UNLOCK_ALL,
    N64_DROPOUT_CAN_REMOVE | N64_DROPOUT_CAN_IDLE | N64_DROPOUT_CAN_JOIN,   /* Versus has no CPU pilots: out, or
                                                    idle (a newcomer may take an idle pilot over) */
    4,
};

/* Survive the reset of the globals between runs (Reentry.cpp). */
#define KEEP __attribute__((section("__DATA,__sfkeep")))
KEEP const n64_host* sHost = nullptr;

/* i64's controllers (n64_host.pad_read; i64 docs/controllers.md): pad k of this device -> port k, in place of
 * libultraship's ControlDeck (libultraship os.cpp gLusHostPadRead), so a controller behaves the same in every
 * game. Online, the netplay code takes this device's controllers from these ports as before. */
extern "C" int (*gLusHostPadRead)(int port, uint16_t* button, int8_t* stick_x, int8_t* stick_y);
static int HostPadRead(int port, uint16_t* button, int8_t* stick_x, int8_t* stick_y) {
    n64_pad_state st{};
    if (sHost == nullptr || sHost->pad_read == nullptr || port < 0 || !sHost->pad_read((uint32_t)port, &st)) {
        return 0;
    }
    *button = st.buttons;
    *stick_x = st.stick_x;
    *stick_y = st.stick_y;
    return 1;
}
extern "C" bool gLusHostPaced; /* libultraship gfx_sdl2.cpp */
/* libultraship gfx_metal.cpp: a picture of the screen for i64's home screen (30 s in, then each minute) */
extern "C" void (*gLusFrameCaptureCallback)(const uint8_t* rgba, uint32_t w, uint32_t h);
extern "C" std::atomic<int> gLusFrameCaptureRequest;
static unsigned sPreviewFrames = 0;

/* i64 decides when it wants a home-screen picture (todo item 20: one rule in i64 for every game) */
static volatile int sPreviewWanted = 0;
extern "C" N64_GAME_EXPORT void n64_game_capture_preview(void) { sPreviewWanted = 1; }

/* What the players are doing (i64 logs it; the conformance suite's PvP pass needs MULTI): the versus level being
 * played (the slots in play: gPlayerInactive), or a mission (one human). */
extern "C" int32_t gGameState;    /* GameState (sf64context.h): GSTATE_PLAY = 7 */
extern "C" int32_t gCurrentLevel; /* LevelId: LEVEL_VERSUS = 20 */
extern "C" int32_t gPlayerInactive[4]; /* versus: the slots nobody plays (sys.h) */
extern "C" N64_GAME_EXPORT int n64_game_phase(uint32_t* humans) {
    const bool play = gGameState == 7;
    uint32_t n = !play ? 0 : 1;
    if (play && gCurrentLevel == 20) { /* the versus level keeps 4 views; count the slots in play */
        n = 0;
        for (int i = 0; i < 4; i++) {
            n += gPlayerInactive[i] == 0;
        }
    }
    if (humans) {
        *humans = n;
    }
    return !play ? 1 /* N64_PHASE_MENU */ : n >= 2 ? 3 /* N64_PHASE_MULTI */ : 2 /* N64_PHASE_SOLO */;
}
static bool PreviewDue(unsigned frame) {
    (void) frame;
    if (!sPreviewWanted) return false;
    sPreviewWanted = 0;
    return true;
}
KEEP bool sRunning = false;
KEEP void* sRenderer = nullptr; /* SDL renderer on the host's window, reused across runs */
KEEP void* sRendererWindow = nullptr;
KEEP bool sOnline = false;
KEEP bool sPeerLeft = false;
KEEP bool sPeerLeftKnown = false;
KEEP const n64_host* sNetHost = nullptr;

int HostSend(const void* data, unsigned size) {
    return sNetHost != nullptr ? sNetHost->net_send(data, size) : -1;
}
int HostSendTo(unsigned machine, const void* data, unsigned size) {
    return sNetHost != nullptr && sNetHost->net_send_to != nullptr ? sNetHost->net_send_to(machine, data, size) : -1;
}
int HostRecv(void* buf, unsigned cap) {
    return sNetHost != nullptr ? sNetHost->net_recv(buf, cap) : 0;
}

/* the host's session events, once per frame */
void PollEvents(void) {
    if (sHost == nullptr || sHost->net_poll_event == nullptr) {
        return;
    }
    uint32_t machine = 0;
    const bool from = sHost->abi_version >= 2 && sHost->net_poll_event_from != nullptr;
    for (int e; (e = from ? sHost->net_poll_event_from(&machine) : sHost->net_poll_event()) != 0;) {
        if (sOnline) {
            SfNet_ExternalEventFrom(e, from ? (int) machine : -1);
        }
        if (e == N64_NET_PEER_LEFT) {
            sPeerLeft = true;
            sPeerLeftKnown = from;   /* with the machine: in the game SfNet decides (drop-outs) */
        }
    }
}

bool SetDataHome(const n64_host* host) {
    if (host->data_dir == nullptr || host->data_dir[0] == '\0') {
        return false;
    }
    setenv("SHIP_HOME", host->data_dir, 1); /* config, saves (default.sav), logs, sf64.o2r, starship.o2r */
    return true;
}

/* online start-up: the host's session blob (its save) over the game channel */
enum { kPhaseNone, kPhaseExchange, kPhaseGame };
int sPhase = kPhaseNone;
int sPlayer = 0;
int sNumPlayers = 0;          /* i64's player table (0 = two players, one per machine) */
unsigned sLocalMask = 0;
int sPadOf[4] = { 0, 0, 0, 0 };
int sMachineOf[4] = { 0, 1, 2, 3 };
int sDropoutMenu = 0;
int sJoining = 0;              /* N64_LAUNCH_JOINING: catch up from the host's log, then play */
#ifndef N64_LAUNCH_DROPOUT_MENU
#define N64_LAUNCH_DROPOUT_MENU (1u << 1)   /* proposed: i64 shows the host a drop-out menu */
#endif
unsigned long long sSeed = 0;
uint32_t sRun = 0;
std::vector<uint8_t> sBlob;
uint32_t sExchangeFrames = 0;
constexpr uint32_t kBlobMagic = 0x5346424C; /* 'SFBL' */

void Put32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
uint32_t Get32(const uint8_t* p) { return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3]; }

bool BeginGame(void) {
    if (sOnline) {
        SfNetExternal x = {};
        x.localplayer = sPlayer;
        x.seed = sSeed;
        x.blob = sBlob.data();
        x.blobsize = (unsigned) sBlob.size();
        x.send = HostSend;
        x.recv = HostRecv;
        x.send_to = HostSendTo;
        x.num_players = sNumPlayers;
        x.local_mask = sLocalMask;
        for (int p = 0; p < 4; p++) x.pad_of_player[p] = sPadOf[p];
        for (int p = 0; p < 4; p++) x.machine_of_player[p] = sMachineOf[p];
        x.dropout_menu = sDropoutMenu;
        x.joining = sJoining;
        if (sHost->log != nullptr) {
            /* the real player numbers (sPlayer is only SfNet's host/guest flag: 0 = the session's host) */
            char players[16] = "";
            size_t n = 0;
            const unsigned mask = sLocalMask != 0 ? sLocalMask : 1u << sPlayer;   /* 0: two players, one each */
            for (int p = 0; p < 4; p++) {
                if ((mask & (1u << p)) && n + 3 < sizeof(players)) n += snprintf(players + n, sizeof(players) - n, "%s%d", n ? "," : "", p + 1);
            }
            sHost->log("sf64: online as the %s, player%s %s (session data %zu bytes)", sPlayer == 0 ? "host" : "guest",
                       strchr(players, ',') ? "s" : "", players, sBlob.size());
        }
        if (SfNet_InitExternal(&x) != 0) {
            return false;
        }
    }
    Port_RunBegin();
    /* the audio thread loads a sequence and its sound bank synchronously when music first starts, and the game
     * thread waits for it (an ~50-110 ms hitch half a second in): load all audio (~10 MB) on LUS's workers now */
    GameEngine_PreloadAudio();
    sPhase = kPhaseGame;
    return true;
}

void SendBlobPacket(uint8_t type) {
    std::vector<uint8_t> pkt(9 + (type == 1 ? sBlob.size() : 0));
    Put32(pkt.data(), kBlobMagic);
    pkt[4] = type;
    Put32(pkt.data() + 5, sRun);
    if (type == 1) {
        std::memcpy(pkt.data() + 9, sBlob.data(), sBlob.size());
    }
    sHost->net_send(pkt.data(), (uint32_t) pkt.size());
}

/* one frame of the exchange: false = give up */
bool ExchangeFrame(void) {
    sExchangeFrames++;
    if (sExchangeFrames > 60 * 60) {
        if (sHost->log != nullptr) {
            sHost->log("sf64: no session data from the other player after a minute");
        }
        return false;
    }
    if (sPlayer == 0 && sExchangeFrames % 6 == 1) {
        SendBlobPacket(1);
    }
    uint8_t buf[2048];
    int n;
    while ((n = sHost->net_recv(buf, sizeof(buf))) > 0) {
        const bool ours = n >= 9 && Get32(buf) == kBlobMagic && Get32(buf + 5) == sRun;
        if (sPlayer == 0) {
            /* the guest's acknowledgement, or its game already talking: it has the blob */
            if (!ours || buf[4] == 2) {
                return BeginGame();
            }
        } else if (ours && buf[4] == 1) {
            sBlob.assign(buf + 9, buf + n);
            for (int i = 0; i < 3; i++) {
                SendBlobPacket(2);
            }
            return BeginGame();
        }
    }
    return true;
}

} // namespace

extern "C" N64_GAME_EXPORT const n64_game_info* n64_game_get_info(void) {
    return &kInfo;
}

extern "C" N64_GAME_EXPORT int n64_game_import_rom(const n64_host* host, const char* rom_path,
                                                   void (*progress)(float, void*), void* user, char* err,
                                                   size_t err_size) {
    namespace fs = std::filesystem;
    /* Before Torch runs: everything so far is static initialisation, the
     * pristine state (else Torch's changes to globals stay after a run) */
    Reentry_SavePristine();
    if (host == nullptr || rom_path == nullptr || host->data_dir == nullptr || host->bundle_dir == nullptr) {
        std::snprintf(err, err_size, "missing folders");
        return 1;
    }
    if (sRunning) {
        std::snprintf(err, err_size, "the game is running");
        return 1;
    }
    if (progress != nullptr) {
        progress(0.0f, user);
    }
    std::error_code ec;
    const fs::path data(host->data_dir);
    const fs::path recipe(host->bundle_dir);
    fs::create_directories(data, ec);
    if (!fs::exists(recipe / "config.yml", ec) || !fs::exists(recipe / "assets" / "yaml", ec)) {
        std::snprintf(err, err_size, "the game's extraction recipe is missing from the module");
        return 1;
    }

    std::vector<uint8_t> rom;
    {
        std::ifstream in(rom_path, std::ios::binary);
        rom.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    if (rom.size() < (8u << 20) || rom.size() > (64u << 20) || (rom.size() % 4) != 0) {
        std::snprintf(err, err_size, "that file isn't an N64 ROM");
        return 1;
    }
    /* Torch wants big-endian (.z64): 80 37 12 40 */
    if (!(rom[0] == 0x80 && rom[1] == 0x37 && rom[2] == 0x12 && rom[3] == 0x40)) {
        if (rom[0] == 0x37 && rom[1] == 0x80) { /* .v64: 16-bit byteswapped */
            for (size_t i = 0; i + 1 < rom.size(); i += 2) {
                std::swap(rom[i], rom[i + 1]);
            }
        } else if (rom[0] == 0x40 && rom[1] == 0x12) { /* .n64: 32-bit little-endian */
            for (size_t i = 0; i + 3 < rom.size(); i += 4) {
                std::swap(rom[i], rom[i + 3]);
                std::swap(rom[i + 1], rom[i + 2]);
            }
        } else {
            std::snprintf(err, err_size, "that file isn't an N64 ROM");
            return 1;
        }
    }

    /* Torch's diagnostics (e.g. an unknown SHA-1) go to <data>/torch.log */
    auto previousLogger = spdlog::default_logger();
    try {
        spdlog::drop("torch");
        auto log = spdlog::basic_logger_mt("torch", (data / "torch.log").string(), true);
        log->flush_on(spdlog::level::info);
        spdlog::set_default_logger(log);
    } catch (const std::exception&) {
    }

    const fs::path o2r = data / "sf64.o2r";
    const fs::path temp = data / "sf64.o2r.importing";
    fs::remove_all(temp, ec);
    std::string outPath;
    bool ok = false;
    std::string why;
    try {
        /* Torch writes <dest>/sf64.o2r (config.yml's output.binary): a scratch
         * folder, so a failed run never leaves a partial archive */
        fs::create_directories(temp, ec);
        auto* c = new Companion(std::move(rom), ArchiveType::O2R, false, recipe.string(), temp.string());
        Companion::Instance = c;
        c->Init(ExportType::Binary);
        outPath = c->GetOutputPath();
        Companion::Instance = nullptr;
        delete c;
        ok = !outPath.empty() && fs::exists(outPath, ec);
        if (outPath.empty()) {
            why = "this isn't Star Fox 64 (USA 1.1)";
        } else if (!ok) {
            why = "not enough space to import the ROM";
        }
    } catch (const std::exception& e) {
        Companion::Instance = nullptr;
        why = std::string("extracting the game data failed: ") + e.what();
    }
    spdlog::drop("torch");
    spdlog::set_default_logger(previousLogger);
    if (ok) {
        fs::rename(outPath, o2r, ec);
        if (ec) {
            fs::remove(o2r, ec);
            fs::rename(outPath, o2r, ec);
        }
        ok = !ec;
        if (!ok) {
            why = "couldn't store the game data";
        }
    }
    fs::remove_all(temp, ec);
    if (!ok) {
        std::snprintf(err, err_size, "%s", why.c_str());
        return 1;
    }
    {
        std::ofstream stamp(o2r.string() + ".recipe", std::ios::trunc);
        stamp << SF64_ASSET_RECIPE << "\n";
    }
    if (progress != nullptr) {
        progress(1.0f, user);
    }
    return 0;
}

/* Online, on the session host: its save (the guests play on it, never write theirs). */
extern "C" N64_GAME_EXPORT uint32_t n64_game_session_blob(const n64_host* host, void* out, uint32_t cap) {
    Reentry_SavePristine();
    if (host == nullptr || sRunning || !SetDataHome(host)) {
        return 0;
    }
    uint32_t n = SfNet_SessionBlob(out, cap);
    if (host->log != nullptr) {
        host->log("sf64: session blob %u bytes", n);
    }
    return n;
}

extern "C" N64_GAME_EXPORT int n64_game_start(const n64_host* host, const n64_launch* launch, char* err,
                                              size_t err_size) {
    if (sRunning) {
        std::snprintf(err, err_size, "already running");
        return 1;
    }
    if (host == nullptr || launch == nullptr || host->abi_version != N64_GAME_ABI_VERSION ||
        launch->abi_version != N64_GAME_ABI_VERSION) {
        std::snprintf(err, err_size, "i64 and this game module disagree on the interface version");
        return 1;
    }
    const bool online = launch->mode == N64_LAUNCH_ONLINE;
    if (online && (host->net_send == nullptr || host->net_recv == nullptr || launch->player_count < 2 ||
                   launch->player_count > 4)) {
        std::snprintf(err, err_size, "online needs i64's game channel and 2-4 players");
        return 1;
    }
    /* Game data: sf64.o2r is imported from the player's ROM (above),
     * starship.o2r comes with the module. */
    if (host->data_dir != nullptr && host->data_dir[0] != '\0') {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path data(host->data_dir);
        const fs::path o2r = data / "sf64.o2r";
        if (!fs::exists(o2r, ec)) {
            std::snprintf(err, err_size, "import your Star Fox 64 ROM first");
            return 1;
        }
        std::ifstream stamp(o2r.string() + ".recipe");
        std::string have;
        if (stamp && std::getline(stamp, have) && have != SF64_ASSET_RECIPE) {
            std::snprintf(err, err_size, "the game data is from another version: import the ROM again");
            return 1;
        }
        if (host->bundle_dir != nullptr && host->bundle_dir[0] != '\0') {
            const fs::path mine = fs::path(host->bundle_dir) / "starship.o2r";
            const fs::path used = data / "starship.o2r";
            if (fs::exists(mine, ec) && fs::path(host->bundle_dir) != data &&
                (!fs::exists(used, ec) || fs::file_size(mine, ec) != fs::file_size(used, ec) ||
                 fs::last_write_time(mine, ec) > fs::last_write_time(used, ec))) {
                fs::copy_file(mine, used, fs::copy_options::overwrite_existing, ec);
            }
        }
        if (!fs::exists(data / "starship.o2r", ec)) {
            std::snprintf(err, err_size, "starship.o2r is missing from the module");
            return 1;
        }
    }
    /* First start: what the module has done so far is static initialisation,
     * the pristine state to come back to after a run. */
    Reentry_SavePristine();

    sHost = host;
    gLusHostPadRead = (host->abi_version >= 2 && host->pad_read != nullptr) ? HostPadRead : nullptr;
    gLusHostPaced = (launch->flags & N64_LAUNCH_HOST_PACED) != 0; /* libultraship: i64 paces the frames */
    sPreviewFrames = 0;
    gLusFrameCaptureCallback = host->offer_title_art;
    SetDataHome(host);
    {
        /* everything unlocked (i64's per-game choice; online the host's, the same flag on every machine): the save
         * gets every planet cleared with medals as it's read (fox_save.c), in a save file of its own */
        gSfUnlockAll = (launch->flags & N64_LAUNCH_UNLOCK_ALL) != 0;
        if (gSfUnlockAll) {
            setenv("SHIP_SAVE_FILE", "unlocked.sav", 1);
        } else {
            unsetenv("SHIP_SAVE_FILE");
        }
        if (gSfUnlockAll && host->log != nullptr) {
            host->log("sf64: everything unlocked (save: unlocked.sav)");
        }
    }
    /* netplay settings come from the environment: none from an earlier run */
    static const char* const kNetVars[] = { "SF64_NET", "SF64_NET_HOST", "SF64_NET_PEER", "SF64_NET_BIND",
                                            "SF64_NET_SERVER", "SF64_NET_ROOM", "SF64_NET_PASSWORD" };
    for (const char* v : kNetVars) {
        unsetenv(v);
    }
    sOnline = online;
    sPeerLeft = false;
    sPeerLeftKnown = false;
    sNetHost = online ? host : nullptr;
    sPlayer = (int) launch->local_machine == 0 ? 0 : 1;   /* SfNet: 0 = the session's host */
    sNumPlayers = 0;
    sLocalMask = 0;
    if (online) {
        sNumPlayers = (int) launch->player_count;
        for (uint32_t p = 0; p < launch->player_count && p < 4; p++) {
            sMachineOf[p] = launch->players[p].machine;
            if (launch->players[p].local) {
                sLocalMask |= 1u << p;
                sPadOf[p] = launch->players[p].pad;
            }
        }
        sDropoutMenu = (launch->flags & N64_LAUNCH_DROPOUT_MENU) != 0;
    }
    sJoining = online && (launch->flags & N64_LAUNCH_JOINING) != 0;
    sSeed = launch->seed;
    sRun = launch->run;
    sBlob.clear();
    if (online && launch->session_blob_size > 0) {
        sBlob.assign((const uint8_t*) launch->session_blob, (const uint8_t*) launch->session_blob + launch->session_blob_size);
    } else if (online && sPlayer == 0) {
        /* i64 doesn't deliver session blobs yet: the host sends its own over the
         * game channel before the game starts (frames in the exchange phase) */
        uint8_t buf[2048];
        uint32_t n = SfNet_SessionBlob(buf, sizeof(buf));
        sBlob.assign(buf, buf + n);
    }
    if (sRendererWindow != host->window) {
        sRenderer = nullptr; /* a different window: LUS creates a new renderer */
        sRendererWindow = host->window;
    }
    LUS_SetExternalWindow(host->window, &sRenderer);
    LUS_SetExternalPacing((launch->flags & N64_LAUNCH_HOST_PACED) != 0);
    GameEngine_SetOnePicturePerHostFrame((launch->flags & N64_LAUNCH_HOST_PACED) != 0 &&
                                         !getenv("SF64_ALL_PICTURES_PER_TICK"));   // test aid: the old way
    gPortHostAudioWrite = host->audio_write;
    gPortHostAudioBuffered = host->audio_buffered;
    LUS_SetExternalAudio(host->audio_write != nullptr);   /* no audio device of our own */

    /* the rollback snapshot ring (16 slots, up to ~5 MB each) in i64's game memory arena
     * (i64 docs/game-memory-arena.md); without one, malloc as before */
    if (host->arena_reserve != nullptr && host->arena_size != 0) {
        const size_t want = ((Snapshot_MaxBytes() * 16) + 0x3FFF) & ~(size_t) 0x3FFF;
        const uint64_t a = want ? host->arena_reserve(want, 0) : 0;
        if (a != 0 && mprotect((void*) (uintptr_t) a, want, PROT_READ | PROT_WRITE) == 0) {
            Snapshot_SetStorage((void*) (uintptr_t) a, want);
            if (host->log) host->log("sf64: snapshots: %zu MB block from the game memory arena", want >> 20);
        } else if (host->log && want) {
            host->log("sf64: snapshots: no room in the game memory arena for %zu MB; using malloc", want >> 20);
        }
    }
    sRunning = true;
    sExchangeFrames = 0;
    if (online && launch->session_blob_size == 0) {
        sPhase = kPhaseExchange;   /* BeginGame once both sides have the host's blob */
        return 0;
    }
    if (!BeginGame()) {
        std::snprintf(err, err_size, "the host's game data didn't arrive or is from another version");
        sRunning = false;
        return 1;
    }
    return 0;
}

#include <chrono>
static uint64_t StatsNowMs() {
    return (uint64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

extern "C" N64_GAME_EXPORT n64_frame_result n64_game_frame(void) {
    if (!sRunning) {
        return N64_GAME_FRAME_EXIT;
    }
    ++sPreviewFrames;
    if (!Port_IsHidden() && PreviewDue(sPreviewFrames) && gLusFrameCaptureCallback) {
        gLusFrameCaptureRequest = 1;
    }
    PollEvents();
    if (sOnline && sPeerLeft && (sPhase != kPhaseGame || !sPeerLeftKnown)) {
        return N64_GAME_FRAME_EXIT; /* a player left before the game ran (or i64 can't say who): back to i64 */
    }
    if (sPhase == kPhaseExchange) {
        return ExchangeFrame() ? N64_GAME_FRAME_CONTINUE : N64_GAME_FRAME_EXIT;
    }
    if (sOnline && SfNet_EndReason()[0]) {
        return N64_GAME_FRAME_EXIT;   /* a desync or the friend gone: i64 shows why (n64_game_exit_message) */
    }
    // speed check: logic ticks per host frame (Star Fox's logic is 30 Hz in most scenes)
    static uint64_t sStatsAt = 0;
    static unsigned sHostFrames = 0, sLogicTicks = 0;
    sHostFrames++;
    if (StatsNowMs() >= sStatsAt) {
        if (sStatsAt && sHost && sHost->log) {
            sHost->log("sf64: %u host frames, %u logic ticks in the last 5 s", sHostFrames, sLogicTicks);
        }
        sHostFrames = sLogicTicks = 0;
        sStatsAt = StatsNowMs() + 5000;
    }
    // a host frame belonging to the last logic tick (gVIsPerFrame refreshes each): its next picture
    if (GameEngine_HostFrameWithoutLogic()) {
        return N64_GAME_FRAME_CONTINUE;
    }
    sLogicTicks++;
    return Port_RunFrame() ? N64_GAME_FRAME_CONTINUE : N64_GAME_FRAME_EXIT;
}

/* i64 keeps the game while its players are in i64's menu. Online the peer
 * waits for us without a limit (SfNet away), as when the app is backgrounded. */
/* the game's pause state (src/engine/fox_play.c), for opening its own pause menu */
extern "C" {
extern int gGameState;      /* GameState: GSTATE_PLAY = 7 */
extern int32_t gPlayState;  /* PLAY_UPDATE = 2, PLAY_PAUSE = 100 */
extern uint8_t gPauseEnabled;
}

/* drop-outs (the session's host): the pilot leaves the match, or stays idle */
extern "C" N64_GAME_EXPORT int n64_game_dropout(uint32_t player, n64_dropout_action action, const uint32_t* selection,
                                                uint32_t selection_count) {
    (void) selection;
    (void) selection_count;
    return SfNet_Dropout((int) player, (int) action);
}

/* joining mid-game (i64 drives the catch-up): one logic tick of the host's log per call, not drawn or heard */
extern "C" void Main_LogicTick(bool resim);   /* src/sys/sys_main.c */
extern "C" void Rollback_AfterTick(void);     /* src/port/Rollback.c */
extern "C" N64_GAME_EXPORT int n64_game_catching_up(uint32_t* done, uint32_t* total) {
    if (!sRunning || !sOnline || sPhase != kPhaseGame || !SfNet_JoinPending()) {
        return 0;
    }
    unsigned d = 0, t = 0;
    SfNet_CatchUpProgress(&d, &t);
    if (done) *done = d;
    if (total) *total = t;
    return 1;
}

extern "C" N64_GAME_EXPORT n64_frame_result n64_game_catch_up_tick(void) {
    if (!sRunning) {
        return N64_GAME_FRAME_EXIT;
    }
    PollEvents();
    if (sPeerLeft && !sPeerLeftKnown) {
        return N64_GAME_FRAME_EXIT;
    }
    if (SfNet_EndReason()[0]) {
        return N64_GAME_FRAME_EXIT;
    }
    if (!SfNet_CatchUpReady()) {
        return N64_GAME_FRAME_WAITING;
    }
    gSfNetCatchUp = 1;
    Main_LogicTick(true);
    Rollback_AfterTick();
    gSfNetCatchUp = 0;
    return N64_GAME_FRAME_CONTINUE;
}

/* the session's host: a newcomer takes over `machine`'s pilots (idle since it left) */
extern "C" N64_GAME_EXPORT int n64_game_admit(uint32_t machine) {
    return SfNet_Admit((int) machine) ? 0 : 1;
}

/* i64 went out of view (1) or came back (0): keep playing, drawing nothing meanwhile (no GPU work). */
extern "C" N64_GAME_EXPORT void n64_game_set_hidden(int hidden) {
    Port_SetHidden(sRunning ? hidden : 0);
    if (sRunning && sHost && sHost->log) {
        sHost->log(hidden ? "sf64: out of view, still running (nothing drawn)" : "sf64: back in view");
    }
}

extern "C" N64_GAME_EXPORT void n64_game_set_paused(int paused) {
    if (!sRunning) {
        return;
    }
    if (sOnline) {
        SfNet_SetAway(paused == 1 ? 1 : 0);
    }
}

extern "C" N64_GAME_EXPORT void n64_game_exit_message(char* out, size_t cap) {
    std::snprintf(out, cap, "%s", sOnline ? SfNet_EndReason() : "");
}

/* Offline, mid-mission: 0 while a Start press would open the game's pause menu (i64 then presses Start itself
 * and keeps running frames until it is open, gPlayState 100). Online: 1 (the friend's game just waits). */
extern "C" N64_GAME_EXPORT int n64_game_pause_ready(void) {
    if (!sRunning || sOnline) {
        return 1;
    }
    return (gGameState == 7 && gPlayState == 2 && gPauseEnabled) ? 0 : 1;
}

extern "C" N64_GAME_EXPORT void n64_game_stop(void) {
    gLusFrameCaptureCallback = nullptr;
    gLusFrameCaptureRequest = 0;
    Port_SetHidden(0);
    if (!sRunning) {
        return;
    }
    if (sPhase == kPhaseGame) {
        GameEngine_WaitPreloads();   /* LUS's loaders must be done before the engine goes */
        Port_RunEnd(1);
    }
    sPhase = kPhaseNone;
    std::vector<uint8_t>().swap(sBlob);
    gPortHostAudioWrite = nullptr;
    gPortHostAudioBuffered = nullptr;
    sOnline = false;
    sNetHost = nullptr;
    LUS_SetExternalWindow(nullptr, nullptr);
    LUS_SetExternalPacing(false);
    GameEngine_SetOnePicturePerHostFrame(false);
    LUS_SetExternalAudio(false);
    Snapshot_SetStorage(nullptr, 0); /* i64 wipes the arena after this */
    if (getenv("SF64_REENTRY_HEAP") && sHost && sHost->log) {
        char rep[200];
        Reentry_HeapReport(rep, sizeof(rep));
        sHost->log("sf64: %s", rep);
    }
    Reentry_RestorePristine();
    sRunning = false;
    gLusHostPadRead = nullptr;
    sHost = nullptr;
}

#endif /* STARSHIP_I64_MODULE */
