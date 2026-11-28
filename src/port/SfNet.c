#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "global.h"
#include "sf64save.h"
#include "ReplayCheck.h"
#include "SfNet.h"
#include "Rollback.h"
#include "Snapshot.h"
#include "n64net_input.h"
#include "n64net_rendezvous.h"
#include "sfnet_build_id.h"
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#if defined(__APPLE__) && TARGET_OS_IOS
#define SFNET_IOS 1
#else
#define SFNET_IOS 0
#endif

/* See SfNet.h. Lockstep (rollback window 0) through n64net_input; the whole game is shared from boot. */

#define SFNET_HS_MAGIC 0x53464e48u /* 'SFNH' handshake */
#define SFNET_HELLO 1
#define SFNET_WELCOME 2
#define SFNET_MISMATCH 3
#define SFNET_BYE 4
#define SFNET_SAVE_MAGIC 0x53465356u /* 'SFSV' the host's save file */
#define SFNET_SAVE_REQ 1
#define SFNET_SAVE_DATA 2
#define SFNET_SYNC_EVERY 30
#define SFNET_STATS_EVERY 900

static int sWanted = -1;
static int sActive = 0;
static int sOffline = 0;
static int sIsHost = 0;
static int sSock = -1;
static struct sockaddr_in sPeer;
static int sHavePeer = 0;
static n64net_input* sNet = NULL;
static unsigned long long sSeed = 1;
static unsigned long long sConfigHash = 0;
static unsigned sBotSeed = 0;
static int sBotFrom = 0; /* SF64_NET_BOT_FROM=tick: the bot takes over from then (scripted menus before) */
static int sWaitSecs = 60;
static int sDropSecs = 20;
static int sPeerLeft = 0;
static int sPeerAway = 0; /* i64 says the other player's app is in the background */
static volatile int sMismatch = 0;
static int sLastTick = -1;
/* joining mid-game: this machine replays the host's input log, unshown and unheard, until its pilots are live */
static int sJoining = 0, sCaughtUp = 0, sCatching = 0;
static unsigned long long sCatchStartUs = 0;
int gSfNetCatchUp = 0;
static int IsLocalPlayer(int p);
static void MachineLeft(int m);
/* with exactly two machines in the session: the one that isn't this one, else -1 */
static int OtherMachine(void);
static unsigned sLeftMachines;
static OSContPad sTickPads[4];
/* who plays: players 0..sNumPlayers-1, sLocalMask = this machine's, sPadOf[p] = its controller for local p */
static int sNumPlayers = 2;
static unsigned sLocalMask = 0;
static int sPadOf[4] = { 0, 0, 0, 0 };
#define SFNET_PAD_RING 128
static OSContPad sUsedPads[SFNET_PAD_RING][4]; /* the pads each tick used (resimulation after going offline) */
static unsigned long long sStallUsecs = 0;
static unsigned sStalls = 0;
static int sDesyncReported = 0;
static char sError[256];
/* inside a host app (i64): why this side ends the match ("" = it doesn't) */
static char sEndReason[200];

static SaveFile sHostSave; /* host: its save file; guest: the host's, received (never written here) */
static int sHaveHostSave = 0;

static int (*sExtSend)(const void* data, unsigned size) = NULL;
static int (*sExtRecv)(void* buf, unsigned cap) = NULL;

/* rollback (SF64_NET_ROLLBACK, default on where snapshots work; in the title/menus and Versus gameplay, lockstep
 * elsewhere: Rollback_Safe) */
#define SFNET_SLOTS 16
#define SFNET_HASH_RING 64
static int sRollback = 0;
/* resync after a desync (n64net_resync_*, SF64_NET_NO_RESYNC=1: off): the host's state comes over, pointers
 * translated (Snapshot_Resync*, n64net_reloc.h) */
static int sResyncOn = 0, sResyncFailed = 0, sResyncLoaded = 0;
static uint32_t sResyncsDone = 0;
static void CbResyncSave(void* user, uint8_t* out);
static void CbResyncLoad(void* user, const uint8_t* in);
/* live resync (no hold) while the rollback window is open; SF64_NET_RESYNC_HOLD=1: always hold */
static int sResyncLive = 0;
static void CbResyncCapture(void* user);
static unsigned sRollbackWindow = 8;
static int sRollbackFrom = 30; /* ticks of rollback-safe state before the window opens */
static int sWindowOpen = 0;
static int sSafeSince = -1;
static unsigned long long sTickHash[SFNET_HASH_RING];
static int sTickHashValid[SFNET_HASH_RING];
static int sLastSyncRecorded = -1;
static unsigned sRollbacks = 0, sRollbackTicks = 0, sMaxDepth = 0, sSkips = 0;

/* test aid: a simulated bad link on sent packets (SF64_NET_SIM_LATENCY/JITTER ms, SF64_NET_SIM_LOSS %) */
#define SIM_QUEUE 1024
typedef struct {
    unsigned long long at;
    unsigned size;
    u8 data[1500];
} SimPacket;
static SimPacket* sSimQueue = NULL;
static int sSimHead = 0, sSimCount = 0;
static unsigned sSimLatency = 0, sSimJitter = 0, sSimLoss = 0, sSimRand = 12345;

static const char* EnvStr(const char* name) {
    const char* v = getenv(name);
    return (v && v[0]) ? v : NULL;
}

static unsigned long long NowUsecs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long) ts.tv_sec * 1000000ull + (unsigned long long) ts.tv_nsec / 1000ull;
}

static FILE* LogFile(void) {
#if SFNET_IOS
    /* iOS: no console for the player; Documents/sfnet.log (Files app) */
    static FILE* f = NULL;
    static int tried = 0;
    if (!tried) {
        char path[1024];
        tried = 1;
        snprintf(path, sizeof(path), "%s/Documents/sfnet.log", getenv("HOME") ? getenv("HOME") : ".");
        f = fopen(path, "w");
    }
    return f ? f : stderr;
#else
    return stderr;
#endif
}

static void NetLog(const char* fmt, ...) {
    va_list ap;
    FILE* out = LogFile();
    va_start(ap, fmt);
    fprintf(out, "SfNet: ");
    vfprintf(out, fmt, ap);
    va_end(ap);
    if (fmt[0] && fmt[strlen(fmt) - 1] != '\n') {
        fputc('\n', out);
    }
    fflush(out);
}

static void NetLogCb(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    NetLog("%s", buf);
}

static unsigned long long Fnv(unsigned long long h, const void* data, size_t len) {
    const unsigned char* p = data;
    size_t i;
    for (i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

/* ------------------------------------------------------------------ transport */

static void RawSend(const void* data, unsigned size) {
    if (sExtSend) {
        sExtSend(data, size);
    } else if (sSock >= 0 && sHavePeer) {
        sendto(sSock, data, size, 0, (struct sockaddr*) &sPeer, sizeof(sPeer));
    }
}

static unsigned SimRand(void) {
    sSimRand = sSimRand * 1103515245u + 12345u;
    return sSimRand >> 8;
}

static void SimFlush(void) {
    unsigned long long now = NowUsecs();
    int i;
    for (i = 0; i < sSimCount;) {
        SimPacket* p = &sSimQueue[(sSimHead + i) % SIM_QUEUE];
        if (p->at <= now) {
            RawSend(p->data, p->size);
            *p = sSimQueue[sSimHead];
            sSimHead = (sSimHead + 1) % SIM_QUEUE;
            sSimCount--;
        } else {
            i++;
        }
    }
}

static int (*sExtSendTo)(unsigned machine, const void* data, unsigned size) = NULL;
static int sMachineOf[4];
static void NetSend(void* user, const uint8_t* data, uint32_t size);

/* n64net's input log for a machine joining mid-game: to that player's machine only */
static void NetSendTo(void* user, int player, const uint8_t* data, uint32_t size) {
    if (sExtSendTo != NULL && player >= 0 && player < 4) {
        sExtSendTo((unsigned) sMachineOf[player], data, size);
        return;
    }
    NetSend(user, data, size);
}

static void NetSend(void* user, const uint8_t* data, uint32_t size) {
    SimPacket* p;
    (void) user;
    if (!sSimQueue) {
        RawSend(data, size);
        return;
    }
    if (sSimLoss && SimRand() % 100 < sSimLoss) {
        return;
    }
    if (sSimCount >= SIM_QUEUE || size > sizeof(p->data)) {
        RawSend(data, size);
        return;
    }
    p = &sSimQueue[(sSimHead + sSimCount) % SIM_QUEUE];
    p->at = NowUsecs() + (unsigned long long) sSimLatency * 1000 +
            (sSimJitter ? (unsigned long long) (SimRand() % (sSimJitter * 1000)) : 0);
    p->size = size;
    memcpy(p->data, data, size);
    sSimCount++;
}

static void SendHandshake(u8 type) {
    u8 buf[24];
    u32 magic = htonl(SFNET_HS_MAGIC);
    memcpy(buf, &magic, 4);
    buf[4] = type;
    memcpy(buf + 5, &sConfigHash, 8);
    memcpy(buf + 13, &sSeed, 8); /* WELCOME: the session's seed (the host's) */
    RawSend(buf, 21);
}

static void SendSave(u8 kind) {
    u8 out[8 + sizeof(SaveFile)];
    u32 m = htonl(SFNET_SAVE_MAGIC);
    unsigned len = 8;
    memset(out, 0, 8);
    memcpy(out, &m, 4);
    out[4] = kind;
    if (kind == SFNET_SAVE_DATA) {
        memcpy(out + 8, &sHostSave, sizeof(SaveFile));
        len += sizeof(SaveFile);
    }
    RawSend(out, len);
}

/* Reads every waiting datagram. Returns 1 once the other machine is known to be in the session. */
static int Poll(void) {
    int started = 0;
    u8 buf[1500];
    if (sSimCount) {
        SimFlush();
    }
    for (;;) {
        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        ssize_t n;
        u32 magic;
        memset(&from, 0, sizeof(from));
        if (sExtRecv) {
            n = sExtRecv(buf, sizeof(buf));
        } else if (sSock >= 0) {
            n = recvfrom(sSock, buf, sizeof(buf), 0, (struct sockaddr*) &from, &fromlen);
        } else {
            n = 0;
        }
        if (n <= 0) {
            break;
        }
        if (n >= 8 && (memcpy(&magic, buf, 4), ntohl(magic) == SFNET_SAVE_MAGIC)) {
            if (buf[4] == SFNET_SAVE_REQ && sIsHost) {
                SendSave(SFNET_SAVE_DATA);
            } else if (buf[4] == SFNET_SAVE_DATA && !sIsHost && n >= 8 + (ssize_t) sizeof(SaveFile)) {
                memcpy(&sHostSave, buf + 8, sizeof(SaveFile));
                sHaveHostSave = 1;
            }
            continue;
        }
        if (n >= 21 && (memcpy(&magic, buf, 4), ntohl(magic) == SFNET_HS_MAGIC)) {
            unsigned long long hash;
            memcpy(&hash, buf + 5, 8);
            if (buf[4] == SFNET_BYE) {
                if (sActive && !sPeerLeft) {
                    NetLog("the other player quit");
                }
                if (sExtSend && OtherMachine() >= 0) {
                    MachineLeft(OtherMachine());   /* two machines: it's the other one (drop-outs) */
                } else if (!sExtSend || !sLeftMachines) {
                    sPeerLeft = 1;
                }
            } else if (sIsHost && buf[4] == SFNET_HELLO) {
                if (!sExtSend) {
                    sPeer = from;
                    sHavePeer = 1;
                }
                if (hash != sConfigHash) {
                    SendHandshake(SFNET_MISMATCH);
                    NetLog("the guest has a different build");
                    continue;
                }
                SendHandshake(SFNET_WELCOME);
                started = 1;
            } else if (!sIsHost && buf[4] == SFNET_WELCOME) {
                memcpy(&sSeed, buf + 13, 8);
                started = 1;
            } else if (!sIsHost && buf[4] == SFNET_MISMATCH) {
                sMismatch = 1;
            }
            continue;
        }
        if (sNet && n64net_input_handle_packet(sNet, buf, (uint32_t) n)) {
            started = 1;
        }
    }
    return started;
}

/* ------------------------------------------------------------------ connect */

/* ---- drop-outs -------------------------------------------------------------------------------
 * A machine leaving doesn't end the match when someone can decide: the session's host (i64's menu ->
 * SfNet_Dropout; until then SF64_TEST_DROPOUT=remove|idle) retires each of its pilots through n64net at
 * an agreed tick on every machine. REMOVE: the pilot leaves the match (out, like a pilot shot down in
 * Battle Royal, and marked inactive like an empty slot); IDLE: nothing pressed. The host leaving, or no
 * one to decide, ends the match as before. */
enum { SFNET_ACT_REMOVE = 2, SFNET_ACT_IDLE = 3 };
static int sMachineOf[4] = { 0, 1, 2, 3 }; /* (declared before NetSendTo) */
static unsigned long long sLeftAtUs = 0;
static int sDropoutMenu = 0;
#define SFNET_DROPOUT_WAIT_US (120ull * 1000000ull)

static int RetirePilot(int p, int action) {
    unsigned char act[2] = { (unsigned char) action, 0 };
    u32 apply = 0;
    if (!sNet || !n64net_input_retire(sNet, p, act, sizeof(act), &apply)) {
        return 1;
    }
    NetLog("pilot %d left: %s from tick %u", p + 1, action == SFNET_ACT_REMOVE ? "removed from the match" : "idle",
           (unsigned) apply);
    return 0;
}

/* machines in this match (i64's player table; 0 players = the classic two, one per machine) */
static int MachineCount(void) {
    unsigned seen = 0;
    int p, n = 0;
    if (sNumPlayers <= 0) {
        return 2;
    }
    for (p = 0; p < sNumPlayers; p++) {
        const int m = sMachineOf[p] & 3;
        if (!(seen & (1u << m))) {
            seen |= 1u << m;
            n++;
        }
    }
    return n;
}

static void MachineLeft(int m) {
    const char* t;
    int p;
    if (m < 0 || m > 3 || (sLeftMachines & (1u << m))) {
        return;
    }
    sLeftMachines |= 1u << m;
    if (!sLeftAtUs) {
        sLeftAtUs = NowUsecs();
    }
    NetLog("machine %d left", m + 1);
    if (m == 0 && !sIsHost) {
        sPeerLeft = 1; /* the host left: the match ends */
        return;
    }
    if (MachineCount() <= 2) {
        sPeerLeft = 1; /* two machines: i64 ends the game (it never offers a drop-out choice then) */
        return;
    }
    if (!sIsHost) {
        return; /* the host decides */
    }
    t = EnvStr("SF64_TEST_DROPOUT");
    if (!t) {
        if (!sDropoutMenu) {
            sPeerLeft = 1; /* no one to decide: the match ends */
        }
        return;
    }
    for (p = 0; p < sNumPlayers; p++) {
        if (sMachineOf[p] == m) {
            RetirePilot(p, strncmp(t, "remove", 6) == 0 ? SFNET_ACT_REMOVE : SFNET_ACT_IDLE);
        }
    }
}

static int OtherMachine(void) {
    int p, other = -1, me = -1;
    for (p = 0; p < sNumPlayers; p++) {
        if (IsLocalPlayer(p)) {
            me = sMachineOf[p];
        }
    }
    for (p = 0; p < sNumPlayers; p++) {
        if (sMachineOf[p] == me) {
            continue;
        }
        if (other >= 0 && sMachineOf[p] != other) {
            return -1; /* more than two machines */
        }
        other = sMachineOf[p];
    }
    return other;
}

/* A newcomer takes over a departed machine's pilots. Only idle ones: their inputs simply go live again at the
 * tick n64net announces. A pilot removed from the match is out of the Versus round (inactive, scores skip it),
 * so taking it over would need the round logic to bring it back: refused (the newcomer plays the next game). */
int SfNet_Admit(int m) {
    u32 mask = 0;
    int p;
    if (!sActive || !sIsHost || !sNet || m <= 0 || m > 3) {
        return 0;
    }
    for (p = 0; p < sNumPlayers; p++) {
        u32 last, apply, size = 2;
        unsigned char act[2] = { 0, 0 };
        if (sMachineOf[p] != m) {
            continue;
        }
        if (!n64net_input_retired(sNet, p, &last, &apply, act, &size) || act[0] != SFNET_ACT_IDLE) {
            NetLog("machine %d can't be taken over now (pilot %d isn't idle)", m + 1, p + 1);
            return 0;
        }
        mask |= 1u << p;
    }
    if (!mask || !n64net_input_admit(sNet, mask)) {
        return 0;
    }
    sLeftMachines &= ~(1u << m);
    if (!sLeftMachines) {
        sLeftAtUs = 0;
    }
    NetLog("machine %d joins in the place of pilots %x: sending it the game so far", m + 1, mask);
    return 1;
}

int SfNet_JoinPending(void) {
    uint32_t live = UINT32_MAX;
    int catching;
    if (!sJoining || sCaughtUp) {
        return 0;
    }
    if (!sActive || !sNet || sOffline) {
        return !sOffline;
    }
    n64net_input_log_ticks(sNet, &live);
    catching = n64net_input_catching_up(sNet) || live == UINT32_MAX || (u32) (sLastTick + 1) < live;
    if (catching && !sCatching) {
        sCatching = 1;
        sCatchStartUs = NowUsecs();
        NetLog("joining the running game: catching up");
    } else if (!catching) {
        sCaughtUp = 1;
        NetLog("caught up at tick %d in %.1f s (live from tick %u)", sLastTick + 1,
               (double) (NowUsecs() - sCatchStartUs) / 1e6, (unsigned) live);
    }
    return catching;
}

int SfNet_CatchUpReady(void) {
    if (!sActive || !sNet || sOffline) {
        return 1;
    }
    Poll();
    {
        static unsigned long long nextNote = 0;
        const unsigned long long now = NowUsecs();
        if (now >= nextNote) {
            uint32_t live = UINT32_MAX;
            const uint32_t have = n64net_input_log_ticks(sNet, &live);
            if (nextNote) {
                NetLog("catching up: next tick %d, %u ticks of the host's log here, live tick %d, catching %d", sLastTick + 1,
                       have, live == UINT32_MAX ? -1 : (int) live, n64net_input_catching_up(sNet));
            }
            nextNote = now + 2000000;
        }
    }
    if (n64net_input_ready(sNet, (u32) (sLastTick + 1))) {
        return 1;
    }
    n64net_input_resend(sNet); /* (as the lockstep wait does: the host streams its log once it hears from us) */
    return 0;
}

void SfNet_CatchUpProgress(unsigned* done, unsigned* total) {
    uint32_t live = UINT32_MAX;
    if (sNet) {
        n64net_input_log_ticks(sNet, &live);
    }
    if (done) *done = (unsigned) (sLastTick + 1);
    if (total) *total = live == UINT32_MAX ? 0 : (unsigned) live;
}

int SfNet_Dropout(int player, int action) {
    if (!sActive || !sIsHost || player < 0 || player >= sNumPlayers) {
        return 1;
    }
    if (action != SFNET_ACT_REMOVE && action != SFNET_ACT_IDLE) {
        return 1;
    }
    return RetirePilot(player, action);
}

/* every tick (also in a resimulation): pilots removed from the match stay out */
static void ApplyDropouts(int tick) {
    int p;
    if (!sNet) {
        return;
    }
    for (p = 0; p < sNumPlayers; p++) {
        u32 last, apply, size = 2;
        unsigned char act[2] = { 0, 0 };
        if (!n64net_input_retired(sNet, p, &last, &apply, act, &size) || (u32) tick < apply ||
            act[0] != SFNET_ACT_REMOVE) {
            continue;
        }
        if (gVersusMode && gGameState == GSTATE_PLAY) {
            gPlayerInactive[p] = true;
            if (gPlayer[p].state != PLAYERSTATE_VS_STANDBY) {
                gPlayer[p].state = PLAYERSTATE_VS_STANDBY;
            }
        }
    }
}

static int PeerGone(void) {
    if (sPeerLeft) {
        return 1;
    }
    if (sLeftMachines) {
        /* someone left: everyone's fine once the host decided (nothing to wait for); else wait for it */
        if (n64net_input_remote_players(sNet) == 0 || n64net_input_ready(sNet, (u32) sLastTick + 1)) {
            return 0;
        }
        return NowUsecs() - sLeftAtUs > SFNET_DROPOUT_WAIT_US;
    }
    if (n64net_input_peer_away(sNet) || sPeerAway) {
        return 0; /* its app is in the background: wait as long as it takes */
    }
    if (n64net_input_peer_silence_usecs(sNet) > (unsigned long long) sDropSecs * 1000000ull) {
        /* silent too long: on the host, the machines whose pilots we wait for have left */
        if (sIsHost && sExtSend) {
            int p;
            for (p = 0; p < sNumPlayers; p++) {
                n64net_pad n;
                if (!IsLocalPlayer(p) && n64net_input_get(sNet, p, (u32) sLastTick + 1, &n)) {
                    MachineLeft(sMachineOf[p]);
                }
            }
            if (sLeftMachines && !sPeerLeft) {
                return PeerGone();
            }
        }
        return 1;
    }
    return 0;
}

static void GoOffline(void) {
    if (sOffline) {
        return;
    }
    sOffline = 1;
    NetLog("%s Playing on offline.", sPeerLeft ? "The other player left." : "Lost the connection to the other player.");
    if (sExtSend && !sEndReason[0]) {   /* in i64: end the match instead of playing on alone */
        snprintf(sEndReason, sizeof(sEndReason), "%s",
                 sPeerLeft ? "Your friend left the game." : "Lost the connection to your friend, so the match was stopped.");
    }
}

static void CreateNet(void) {
    n64net_input_config cfg;
    const char* s;
    memset(&cfg, 0, sizeof(cfg));
    if (sLocalMask == 0) { /* stand-alone / older hosts: two players, one per machine */
        sNumPlayers = 2;
        sLocalMask = 1u << (sIsHost ? 0 : 1);
        sPadOf[sIsHost ? 0 : 1] = 0;
    }
    cfg.num_players = sNumPlayers;
    cfg.local_player = SfNet_LocalPlayer();
    cfg.local_mask = sLocalMask;
    cfg.session_id = (u32) (sConfigHash ^ (sConfigHash >> 32));
    cfg.input_delay = (s = EnvStr("SF64_NET_DELAY")) ? (u32) atoi(s) : 2;
    cfg.rollback_window = 0; /* lockstep */
    cfg.ticks_per_second = 30;
    cfg.joining = sJoining;
    cfg.send = NetSend;
    cfg.send_to = NetSendTo;
    cfg.log = NetLogCb;
    sNet = n64net_input_create(&cfg);
    n64net_input_set_auto_delay(sNet, cfg.input_delay, sRollback ? 3 : 6);
    sResyncOn = 0;
    sResyncFailed = 0;
    sResyncsDone = 0;
    if (sNet && !EnvStr("SF64_NET_NO_RESYNC") && Snapshot_ResyncSize()) {
        sResyncOn = 1;
        n64net_resync_enable(sNet, sIsHost, (uint32_t) Snapshot_ResyncSize(), CbResyncSave, CbResyncLoad, NULL);
        sResyncLive = !EnvStr("SF64_NET_RESYNC_HOLD");
    }
}

/* Waits for the host's save (guest) */
static int GetHostSave(void) {
    unsigned long long deadline = NowUsecs() + (unsigned long long) sWaitSecs * 1000000ull, next = 0;
    while (!sIsHost && !sHaveHostSave) {
        unsigned long long now;
        Poll();
        now = NowUsecs();
        if (now > deadline || sPeerLeft) {
            snprintf(sError, sizeof(sError), "Netplay: didn't receive the host's save data.");
            return -1;
        }
        if (now >= next) {
            SendSave(SFNET_SAVE_REQ);
            next = now + 50000;
        }
        usleep(1000);
    }
    return 0;
}

static void Activate(void) {
    sActive = 1;
    sLastTick = -1;
    if (sRollback) {
        Snapshot_Init(SFNET_SLOTS);
    }
    NetLog("connected as player %d (%s, input delay %u, build %s, seed %llu)", sIsHost ? 1 : 2,
           sRollback ? "rollback in menus and Versus" : "lockstep",
           n64net_input_get_delay(sNet), SFNET_BUILD_ID, sSeed);
}

static int ConnectSocket(void) {
    const char* s;
    const char* server = EnvStr("SF64_NET_SERVER");
    int port = server ? 0 : (sIsHost ? 7401 : 7402);
    struct sockaddr_in local;
    unsigned long long deadline, nextHello = 0;

    if ((s = EnvStr("SF64_NET_PORT"))) {
        port = atoi(s);
    }
    if (!sIsHost && !server) {
        char host[128];
        int peerport = 7401;
        const char* peer = EnvStr("SF64_NET_PEER");
        const char* colon = peer ? strrchr(peer, ':') : NULL;
        if (!peer) {
            snprintf(sError, sizeof(sError), "Netplay: the guest needs SF64_NET_PEER=host:port");
            return -1;
        }
        snprintf(host, sizeof(host), "%.*s", colon ? (int) (colon - peer) : (int) strlen(peer), peer);
        if (colon) {
            peerport = atoi(colon + 1);
        }
        memset(&sPeer, 0, sizeof(sPeer));
        sPeer.sin_family = AF_INET;
        sPeer.sin_port = htons((u16) peerport);
        if (inet_pton(AF_INET, host, &sPeer.sin_addr) != 1) {
            snprintf(sError, sizeof(sError), "Netplay: SF64_NET_PEER must be an IPv4 address:port");
            return -1;
        }
        sHavePeer = 1;
    }

    sSock = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons((u16) port);
    if (sSock < 0 || bind(sSock, (struct sockaddr*) &local, sizeof(local)) < 0) {
        snprintf(sError, sizeof(sError), "Netplay: can't use UDP port %d: %s", port, strerror(errno));
        return -1;
    }
    fcntl(sSock, F_SETFL, fcntl(sSock, F_GETFL, 0) | O_NONBLOCK);

    if (server) {
        char game[96];
        N64NetRendezvousConfig rc;
        N64NetRendezvousResult res;
        snprintf(game, sizeof(game), "sf64-us+%s", SFNET_BUILD_ID);
        memset(&rc, 0, sizeof(rc));
        memset(&res, 0, sizeof(res));
        rc.server = server;
        rc.game = game;
        rc.room = EnvStr("SF64_NET_ROOM");
        rc.password = EnvStr("SF64_NET_PASSWORD");
        rc.is_host = sIsHost;
        rc.force_relay = EnvStr("SF64_NET_RELAY") && atoi(EnvStr("SF64_NET_RELAY"));
        rc.wait_secs = sWaitSecs;
        rc.log = NetLogCb;
        if (n64net_rendezvous_connect(sSock, &rc, &res) != 0) {
            snprintf(sError, sizeof(sError), "Netplay: couldn't connect through the room server (%s).", res.error);
            return -1;
        }
        sPeer = res.peer;
        sHavePeer = 1;
        NetLog("room %s, %s connection", res.room, res.relayed ? "relayed" : "direct");
    }

    CreateNet();
    NetLog("%s on UDP %d, waiting up to %d s", sIsHost ? "host" : "guest", port, sWaitSecs);
    deadline = NowUsecs() + (unsigned long long) sWaitSecs * 1000000ull;
    for (;;) {
        unsigned long long now;
        if (Poll()) {
            break;
        }
        if (sMismatch) {
            snprintf(sError, sizeof(sError), "Netplay: the other player has a different build of the game.");
            return -1;
        }
        now = NowUsecs();
        if (now > deadline) {
            snprintf(sError, sizeof(sError), "Netplay: the other player didn't connect within %d seconds.", sWaitSecs);
            return -1;
        }
        if (!sIsHost && now >= nextHello) {
            SendHandshake(SFNET_HELLO);
            nextHello = now + 100000;
        }
        usleep(1000);
    }
    return GetHostSave();
}

static void ReadEnvCommon(void) {
    const char* s;
    if ((s = EnvStr("SF64_NET_BOT"))) sBotSeed = (unsigned) strtoul(s, NULL, 0) | 1;
    if ((s = EnvStr("SF64_NET_BOT_FROM"))) sBotFrom = atoi(s);
    if ((s = EnvStr("SF64_NET_WAIT_SECS"))) sWaitSecs = atoi(s);
    if ((s = EnvStr("SF64_NET_DROP_SECS"))) sDropSecs = atoi(s) > 0 ? atoi(s) : 20;
    sRollback = !(EnvStr("SF64_NET_ROLLBACK") && atoi(EnvStr("SF64_NET_ROLLBACK")) == 0) && Snapshot_Supported();
    if ((s = EnvStr("SF64_NET_ROLLBACK_WINDOW"))) sRollbackWindow = (unsigned) atoi(s);
    if ((s = EnvStr("SF64_NET_ROLLBACK_FROM"))) sRollbackFrom = atoi(s);
    if ((s = EnvStr("SF64_NET_SIM_LATENCY"))) sSimLatency = (unsigned) atoi(s);
    if ((s = EnvStr("SF64_NET_SIM_JITTER"))) sSimJitter = (unsigned) atoi(s);
    if ((s = EnvStr("SF64_NET_SIM_LOSS"))) sSimLoss = (unsigned) atoi(s);
    if ((sSimLatency || sSimJitter || sSimLoss) && !sSimQueue) {
        sSimQueue = calloc(SIM_QUEUE, sizeof(SimPacket));
        sSimRand ^= (unsigned) getpid();
        NetLog("simulating %u ms + %u ms jitter, %u%% loss on sent packets", sSimLatency, sSimJitter, sSimLoss);
    }
}

/* test aid SF64_NET_EXTERNAL_TEST=1: stands in for i64 (SfNet_InitExternal) with a plain UDP socket as the game
 * channel (host 7401, guest 7402 -> 127.0.0.1:7401) and the session blob through a file (SF64_NET_EXTERNAL_BLOB) */
static int sTestSock = -1;
static struct sockaddr_in sTestPeer;
static int sTestHavePeer = 0;

static int TestSend(const void* data, unsigned size) {
    return sTestHavePeer ? (int) sendto(sTestSock, data, size, 0, (struct sockaddr*) &sTestPeer, sizeof(sTestPeer)) : -1;
}

static int TestRecv(void* buf, unsigned cap) {
    struct sockaddr_in from;
    socklen_t len = sizeof(from);
    ssize_t n = recvfrom(sTestSock, buf, cap, 0, (struct sockaddr*) &from, &len);
    if (n > 0 && !sTestHavePeer) {
        sTestPeer = from;
        sTestHavePeer = 1;
    }
    return n > 0 ? (int) n : 0;
}

static void ExternalTest(unsigned long long seed) {
    int host = EnvStr("SF64_NET_HOST") && atoi(EnvStr("SF64_NET_HOST"));
    const char* path = EnvStr("SF64_NET_EXTERNAL_BLOB");
    static u8 blob[4096];
    unsigned blobsize = 0;
    struct sockaddr_in local;
    SfNetExternal x;
    int i;

    sTestSock = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_port = htons(host ? 7401 : 7402);
    bind(sTestSock, (struct sockaddr*) &local, sizeof(local));
    fcntl(sTestSock, F_SETFL, fcntl(sTestSock, F_GETFL, 0) | O_NONBLOCK);
    if (host) {
        FILE* f;
        blobsize = SfNet_SessionBlob(blob, sizeof(blob));
        f = path ? fopen(path, "wb") : NULL;
        if (f) {
            fwrite(blob, 1, blobsize, f);
            fclose(f);
        }
    } else {
        memset(&sTestPeer, 0, sizeof(sTestPeer));
        sTestPeer.sin_family = AF_INET;
        sTestPeer.sin_port = htons(7401);
        inet_pton(AF_INET, "127.0.0.1", &sTestPeer.sin_addr);
        sTestHavePeer = 1;
        for (i = 0; i < 200 && !blobsize; i++) {
            FILE* f = path ? fopen(path, "rb") : NULL;
            if (f) {
                blobsize = (unsigned) fread(blob, 1, sizeof(blob), f);
                fclose(f);
            }
            if (!blobsize) usleep(50000);
        }
        for (i = 0; i < 3; i++) TestSend("hi", 2); /* the host learns the address (i64 knows it already) */
    }
    memset(&x, 0, sizeof(x));
    x.localplayer = host ? 0 : 1;
    x.seed = seed;
    x.blob = blob;
    x.blobsize = blobsize;
    x.send = TestSend;
    x.recv = TestRecv;
    if (SfNet_InitExternal(&x) != 0) {
        NetLog("%s", sError);
        exit(1);
    }
}

/* Settings file for machines without environment variables (iPhone: Documents/netplay.cfg; elsewhere
 * SF64_NET_CONFIG=<file>): one KEY=VALUE per line (SF64_* keys only, '#' comments). The environment wins. */
static void LoadConfigFile(void) {
    char path[1024], line[512];
    FILE* f;
    int n = 0;
    if (EnvStr("SF64_NET_CONFIG")) {
        snprintf(path, sizeof(path), "%s", EnvStr("SF64_NET_CONFIG"));
    } else if (SFNET_IOS) {
        snprintf(path, sizeof(path), "%s/Documents/netplay.cfg", getenv("HOME") ? getenv("HOME") : ".");
    } else {
        return;
    }
    f = fopen(path, "r");
    if (!f) {
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        char* eq;
        size_t len;
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "SF64_", 5) != 0 || !(eq = strchr(p, '='))) {
            continue;
        }
        *eq = '\0';
        len = strlen(eq + 1);
        while (len && (eq[len] == '\n' || eq[len] == '\r' || eq[len] == ' ')) eq[len--] = '\0';
        setenv(p, eq + 1, 0);
        n++;
    }
    fclose(f);
    NetLog("%d settings from %s", n, path);
}

int SfNet_Wanted(void) {
    if (sWanted < 0) {
        LoadConfigFile();
        sWanted = EnvStr("SF64_NET_HOST") || EnvStr("SF64_NET_PEER") ||
                  (EnvStr("SF64_NET_SERVER") && EnvStr("SF64_NET_ROOM")) || EnvStr("SF64_NET_EXTERNAL_TEST");
    }
    return sWanted;
}

unsigned long long SfNet_Init(unsigned long long seed) {
    if (!SfNet_Wanted() || sActive) {
        return seed;
    }
    sSeed = seed;
    ReadEnvCommon();
    if (EnvStr("SF64_NET_EXTERNAL_TEST")) {
        ExternalTest(seed);
        return sSeed;
    }
    sIsHost = EnvStr("SF64_NET_HOST") && atoi(EnvStr("SF64_NET_HOST"));
    if (sIsHost) {
        Save_ReadEeprom(&sHostSave); /* the save the guest will play on */
        sHaveHostSave = 1;
    }
    /* everything that must be equal on both machines (the seed comes from the host) */
    sConfigHash = Fnv(0xcbf29ce484222325ull, SFNET_BUILD_ID, strlen(SFNET_BUILD_ID));
    if (ConnectSocket() != 0) {
        NetLog("%s", sError);
        exit(1);
    }
    Activate();
    return sSeed;
}

/* ------------------------------------------------------------------ host app (i64) */

#define SFNET_BLOB_MAGIC 0x53465342u /* 'SFSB' */

const char* SfNet_EndReason(void) {
    return sEndReason;
}

unsigned SfNet_SessionBlob(void* out, unsigned cap) {
    u32 h[2] = { SFNET_BLOB_MAGIC, 1 };
    SaveFile save;
    if (sizeof(h) + sizeof(SaveFile) > cap) {
        return 0;
    }
    Save_ReadEeprom(&save);
    memcpy(out, h, sizeof(h));
    memcpy((u8*) out + sizeof(h), &save, sizeof(SaveFile));
    return (unsigned) (sizeof(h) + sizeof(SaveFile));
}

int SfNet_InitExternal(const SfNetExternal* x) {
    const u32* h = x->blob;
    ReadEnvCommon();
    sExtSend = x->send;
    sExtRecv = x->recv;
    sExtSendTo = x->send_to;
    sIsHost = x->localplayer == 0;
    sSeed = x->seed;
    sLocalMask = 0;
    sLeftMachines = 0;
    sLeftAtUs = 0;
    sDropoutMenu = x->dropout_menu;
    sJoining = x->joining != 0;
    sCaughtUp = 0;
    sCatching = 0;
    if (x->num_players >= 2 && x->num_players <= 4 && x->local_mask != 0) {
        int p;
        sNumPlayers = x->num_players;
        sLocalMask = x->local_mask & ((1u << sNumPlayers) - 1);
        for (p = 0; p < 4; p++) {
            sPadOf[p] = x->pad_of_player[p];
            sMachineOf[p] = x->machine_of_player[p];
        }
    }
    sWanted = 1;
    if (!h || x->blobsize < 8 + sizeof(SaveFile) || h[0] != SFNET_BLOB_MAGIC || h[1] != 1) {
        snprintf(sError, sizeof(sError), "Netplay: the host's session data is missing or from another version.");
        return -1;
    }
    memcpy(&sHostSave, (const u8*) x->blob + 8, sizeof(SaveFile));
    sHaveHostSave = 1;
    sConfigHash = Fnv(0xcbf29ce484222325ull, &sSeed, sizeof(sSeed));
    CreateNet();
    Activate();
    NetLog("running on the host app's connection");
    return 0;
}

void SfNet_ExternalEventFrom(int event, int machine) {
    if (event == SFNET_PEER_LEFT && machine >= 0) {
        MachineLeft(machine);
        return;
    }
    SfNet_ExternalEvent(event);
}

void SfNet_ExternalEvent(int event) {
    if (event == SFNET_PEER_AWAY) {
        sPeerAway = 1;
    } else if (event == SFNET_PEER_BACK) {
        sPeerAway = 0;
    } else if (event == SFNET_PEER_LEFT) {
        sPeerLeft = 1;
    }
}

/* ------------------------------------------------------------------ per tick */

int SfNet_Active(void) {
    return sActive && !sOffline;
}

int SfNet_InSession(void) {
    return sActive; /* stays after a disconnect (the match keeps its two players) */
}

int SfNet_LocalPlayer(void) {
    int p;
    for (p = 0; p < 4; p++) {
        if (sLocalMask & (1u << p)) {
            return p;
        }
    }
    return sIsHost ? 0 : 1;
}

static int IsLocalPlayer(int p) {
    return (sLocalMask & (1u << p)) != 0;
}

static n64net_pad ToNet(const OSContPad* p) {
    n64net_pad n;
    memset(&n, 0, sizeof(n));
    n.buttons = p->button;
    n.stick_x = p->stick_x;
    n.stick_y = p->stick_y;
    n.rstick_x = p->right_stick_x;
    n.rstick_y = p->right_stick_y;
    return n;
}

static void FromNet(const n64net_pad* n, OSContPad* p) {
    memset(p, 0, sizeof(*p));
    p->button = n->buttons;
    p->stick_x = n->stick_x;
    p->stick_y = n->stick_y;
    p->right_stick_x = n->rstick_x;
    p->right_stick_y = n->rstick_y;
}

/* `local`: this machine's 4 controllers (index = its own controller number) */
static void ExchangeTick(int tick, const OSContPad* local) {
    int p;
    if (sOffline) {
        for (p = 0; p < 4; p++) {
            if (p < sNumPlayers && IsLocalPlayer(p)) {
                sTickPads[p] = local[sPadOf[p] & 3];
            } else {
                memset(&sTickPads[p], 0, sizeof(sTickPads[0]));
            }
        }
        return;
    }
    {
        n64net_pad pads[N64NET_INPUT_MAX_PLAYERS];
        memset(pads, 0, sizeof(pads));
        for (p = 0; p < sNumPlayers; p++) {
            if (IsLocalPlayer(p)) {
                pads[p] = ToNet(&local[sPadOf[p] & 3]);
            }
        }
        n64net_input_set_local_pads(sNet, (u32) tick, pads);
    }
    if (!n64net_input_ready(sNet, (u32) tick)) {
        unsigned long long start = NowUsecs(), lastCheck = start;
        sStalls++;
        while (!n64net_input_ready(sNet, (u32) tick)) {
            unsigned long long now;
            Poll();
            n64net_input_resend(sNet);
            now = NowUsecs();
            if (sPeerLeft || now - lastCheck > 1000000) {
                lastCheck = now;
                if (PeerGone()) {
                    sStallUsecs += now - start;
                    GoOffline();
                    ExchangeTick(tick, local);
                    return;
                }
            }
            usleep(250);
        }
        sStallUsecs += NowUsecs() - start;
    }
    for (p = 0; p < 4; p++) {
        n64net_pad n;
        if (p >= sNumPlayers) {
            memset(&sTickPads[p], 0, sizeof(sTickPads[0]));
            continue;
        }
        n64net_input_get(sNet, p, (u32) tick, &n);
        FromNet(&n, &sTickPads[p]);
    }
}

void SfNet_FilterPads(OSContPad* pads, int tick) {
    int i;
    if (!sActive) {
        return;
    }
    ApplyDropouts(tick);
    if (gRollbackResim && sOffline) {
        memcpy(sTickPads, sUsedPads[tick % SFNET_PAD_RING], sizeof(sTickPads));
    } else if (gRollbackResim) {
        /* resimulation: the ledger's inputs for that tick (confirmed, or the newest prediction) */
        int p;
        for (p = 0; p < 4; p++) {
            n64net_pad n;
            if (p >= sNumPlayers) {
                memset(&sTickPads[p], 0, sizeof(sTickPads[0]));
                continue;
            }
            n64net_input_get(sNet, p, (u32) tick, &n);
            FromNet(&n, &sTickPads[p]);
        }
    } else if (!sOffline) {
        Poll();
    }
    if (!gRollbackResim && tick != sLastTick) {
        OSContPad local[4]; /* this machine's own controllers (its first is always controller 1) */
        int t;
        memcpy(local, pads, sizeof(local));
        if (sBotSeed && tick >= sBotFrom) {
            ReplayCheck_BotPad(tick, sBotSeed, &local[0]);
        }
        /* ticks in which the game read no pads still get an input (unchanged): the ledgers stay in step */
        for (t = sLastTick + 1; t <= tick; t++) {
            ExchangeTick(t, local);
            memcpy(sUsedPads[t % SFNET_PAD_RING], sTickPads, sizeof(sTickPads));
        }
        sLastTick = tick;
    }
    {
        static int traceFrom = -2, traceTo = -1;
        if (traceFrom == -2) {
            const char* e = EnvStr("SF64_NET_TRACE");
            traceFrom = -1;
            if (e) sscanf(e, "%d:%d", &traceFrom, &traceTo);
        }
        if (tick >= traceFrom && tick <= traceTo) {
            NetLog("trace tick %d: local %04x, used P1 %04x P2 %04x", tick, pads[0].button, sTickPads[0].button,
                   sTickPads[1].button);
        }
    }
    for (i = 0; i < 4; i++) {
        if (i < sNumPlayers) {
            pads[i] = sTickPads[i];
            pads[i].err_no = 0;
        } else {
            memset(&pads[i], 0, sizeof(pads[i]));
            pads[i].err_no = 8; /* CONT_NO_RESPONSE_ERROR: unplugged */
        }
    }
}

void SfNet_EndTick(int tick, unsigned long long hash) {
    u32 dtick;
    u8 dkind;
    if (!sActive || sOffline) {
        return;
    }
    Poll();
    if (PeerGone()) {
        GoOffline();
        return;
    }
    {
        static int desyncAt = -2;
        if (desyncAt == -2) {
            desyncAt = EnvStr("SF64_NET_TEST_DESYNC") ? atoi(EnvStr("SF64_NET_TEST_DESYNC")) : -1;
        }
        static int resyncAt = -2;
        if (resyncAt == -2) { /* test: a resync of states in step (SF64_NET_RELOC_DUMP: compare them) */
            resyncAt = EnvStr("SF64_NET_TEST_RESYNC") ? atoi(EnvStr("SF64_NET_TEST_RESYNC")) : -1;
        }
        if (tick == resyncAt && sIsHost && sResyncOn) {
            n64net_resync_request(sNet);
            NetLog("test resync requested at tick %d", tick);
        }
        if (tick == desyncAt && sIsHost) {   /* (one side only, or both change alike) */
            extern s32 sRandSeed1;
            sRandSeed1 = sRandSeed1 % 29000 + 1 + (sRandSeed1 == 1);
            NetLog("test desync injected at tick %d", tick);
        }
    }
    /* every tick is confirmed in lockstep; with rollback the rollback point records confirmed ticks */
    if (!sRollback && tick % SFNET_SYNC_EVERY == 0) {
        n64net_sync_record(sNet, (u32) tick, 0, (u32) (hash ^ (hash >> 32)));
    }
    if (!sDesyncReported && n64net_sync_desynced(sNet, &dtick, &dkind)) {
        sDesyncReported = 1;
        NetLog("DESYNC detected at tick %u%s", dtick, sResyncOn ? ": getting back in step (resync)" : "");
    }
    {
        uint32_t done = 0;
        const int rs = sResyncOn ? n64net_resync_status(sNet, NULL, &done) : (sDesyncReported ? 2 : 0);
        if (rs == 2 && sDesyncReported && !sResyncFailed) {
            sResyncFailed = 1;
            if (sExtSend && !sEndReason[0]) {
                snprintf(sEndReason, sizeof(sEndReason),
                         "The two games got out of step, so the match was stopped. (Both logs have the details.)");
            }
        }
        if (done != sResyncsDone) { /* back in step: a later desync is reported (and resynced) again */
            sResyncsDone = done;
            sDesyncReported = 0;
            NetLog("back in step (resync %u)", done);
        }
    }
    if (tick % SFNET_STATS_EVERY == 0 && tick > 0) {
        n64net_input_stats st;
        n64net_input_get_stats(sNet, &st);
        NetLog("tick %d, sync checks matched %u%s, stalls %u (%.2f s), delay %u, rtt avg %u ms max %u ms, "
               "rollbacks %u (%u ticks, max %u), skips %u, save %.2f ms", tick,
               n64net_sync_matched(sNet), sDesyncReported ? " (DESYNC)" : "", sStalls, (double) sStallUsecs / 1e6,
               n64net_input_get_delay(sNet), st.rtt_avg_usecs / 1000, st.rtt_max_usecs / 1000, sRollbacks,
               sRollbackTicks, sMaxDepth, sSkips, Snapshot_LastSaveMs());
    }
}

extern int gSfUnlockAll; /* src/engine/fox_save.c */

int SfNet_SaveRead(void* saveFile) {
    /* the guest plays on the host's save; with everything unlocked the host does too (the session blob was made
     * from its normal save before the run, while the run's own file is unlocked.sav: both sides read the same bytes) */
    if (!sActive || !sHaveHostSave || (sIsHost && !gSfUnlockAll)) {
        return 0;
    }
    memcpy(saveFile, &sHostSave, sizeof(SaveFile));
    return 1;
}

int SfNet_SaveWriteBlocked(void) {
    return sActive && !sIsHost; /* never overwrite the guest's own save with the host's */
}

void SfNet_Shutdown(void) {
    int i;
    if (sActive && !sOffline) {
        for (i = 0; i < 3; i++) {
            SendHandshake(SFNET_BYE);
        }
    }
}

/* The pilots this device shows (its local players), in view order. Online today: this machine's one pilot.
 * Test: SF64_TEST_VIEWS="0,2" shows those pilots' views (offline too) in the layout for that many views. */
static int sTestViews[4], sTestViewCount = -1;

static void TestViewsInit(void) {
    if (sTestViewCount >= 0) {
        return;
    }
    sTestViewCount = 0;
    const char* v = EnvStr("SF64_TEST_VIEWS");
    for (const char* q = v; q && *q && sTestViewCount < 4; q++) {
        if (*q >= '0' && *q <= '3') {
            sTestViews[sTestViewCount++] = *q - '0';
        }
    }
}

int SfNet_ViewCount(int camCount) {
    static int split = -1;
    if (split < 0) {
        const char* v = EnvStr("SF64_NET_VIEW");
        split = v && !strcmp(v, "split");
    }
    if (camCount != 4 || split) {
        return 0;
    }
    TestViewsInit();
    if (sTestViewCount > 0) {
        return sTestViewCount;
    }
    if (!sActive) {
        return 0;
    }
    { /* this machine's players (stays after a disconnect: the view doesn't jump) */
        int p, n = 0;
        for (p = 0; p < sNumPlayers; p++) {
            n += IsLocalPlayer(p);
        }
        return n > 0 ? n : 1;
    }
}

int SfNet_ViewPilot(int view) {
    TestViewsInit();
    if (sTestViewCount > 0) {
        return (view >= 0 && view < sTestViewCount) ? sTestViews[view] : -1;
    }
    {
        int p, v = 0;
        for (p = 0; p < sNumPlayers; p++) {
            if (IsLocalPlayer(p) && v++ == view) {
                return p;
            }
        }
    }
    return view == 0 ? SfNet_LocalPlayer() : -1;
}

int SfNet_ViewOf(int pilot) {
    for (int v = 0; v < SfNet_ViewCount(4); v++) {
        if (SfNet_ViewPilot(v) == pilot) {
            return v;
        }
    }
    return -1;
}

float OTRGetDimensionFromLeftEdge(float v);   /* port/Engine.cpp: the screen's edges in N64 coordinates */
float OTRGetDimensionFromRightEdge(float v);

void SfNet_ViewRect(int view, float* x, float* y, float* w, float* h) {
    const int k = SfNet_ViewCount(4);
    if (k <= 1) { /* one pilot: the whole screen */
        *x = 0, *y = 0, *w = 320, *h = 240;
    } else if (k == 2) {
        /* two: side by side across the whole screen (a wide screen's margins too), each 4:3 and as tall as fits
           (a 4:3 screen: the top quarters, centred vertically) */
        const float left = OTRGetDimensionFromLeftEdge(0.0f), right = OTRGetDimensionFromRightEdge(320.0f);
        const float vw = (right - left) / 2;
        float vh = vw * 3 / 4;
        if (vh > 240) {
            vh = 240;
        }
        *x = left + view * vw, *y = (240 - vh) / 2, *w = vw, *h = vh;
    } else { /* three or four: the game's own quarters */
        *x = (float) ((view % 2) * 160), *y = (float) ((view / 2) * 120), *w = 160, *h = 120;
    }
}

/* the projection's aspect for this device's views (all of a layout have one shape): theirs when it isn't 4:3
   (two views on a very wide screen: capped at the full height); `fallback` otherwise */
float SfNet_ViewAspect(int camCount, float fallback) {
    float x, y, w, h;
    if (SfNet_ViewCount(camCount) <= 1) {
        return fallback;
    }
    SfNet_ViewRect(0, &x, &y, &w, &h);
    return (h > 0) ? w / h : fallback;
}

int SfNet_SfxPilot(int camCount) {
    return SfNet_ViewCount(camCount) == 1 ? SfNet_ViewPilot(0) : -1;
}

int SfNet_FullView(int camCount) {
    return SfNet_ViewCount(camCount) > 0;
}

/* ------------------------------------------------------------------ rollback */

int SfNet_RollbackActive(void) {
    return sActive && !sOffline && sRollback;
}

static void CbSave(void* user, uint32_t slot) {
    (void) user;
    Snapshot_Save((int) slot);
}

static void CbLoad(void* user, uint32_t slot) {
    (void) user;
    Snapshot_Load((int) slot);
    ReplayCheck_SetTick((int) n64net_rollback_callback_tick(sNet)); /* the state before that tick */
}

static void CbAdvance(void* user) {
    int t;
    (void) user;
    Rollback_Step();
    t = ReplayCheck_GetTick();
    sTickHash[t % SFNET_HASH_RING] = ReplayCheck_StateHash();
    sTickHashValid[t % SFNET_HASH_RING] = t;
}

/* all inputs up to tick - 1 confirmed (the ones the current state was built from) */
static void WaitConfirmed(int tick) {
    while (tick > 0 && !sOffline) {
        uint32_t c = n64net_input_confirmed_tick(sNet);
        if (c != UINT32_MAX && (int) c >= tick - 1) {
            break;
        }
        Poll();
        n64net_input_resend(sNet);
        if (PeerGone()) {
            GoOffline();
        }
        usleep(250);
    }
}

void SfNet_RollbackPoint(void) {
    const int tick = ReplayCheck_GetTick(); /* the state now = before tick `tick` */
    const int safe = Rollback_Safe();
    int want, closing = 0, depth, t;
    n64net_rollback_callbacks cb;
    uint32_t confirmed;

    if (!safe) {
        sSafeSince = -1;
    } else if (sSafeSince < 0) {
        sSafeSince = tick;
    }
    want = safe && tick >= sSafeSince + sRollbackFrom;
    if (sWindowOpen && !want) {
        /* leaving rollback-safe play (a state change is pending): settle every prediction first; the correction
         * below may even cancel the change */
        WaitConfirmed(tick);
        closing = 1;
    } else if (!sWindowOpen && want) {
        n64net_input_set_window(sNet, sRollbackWindow);
        sWindowOpen = 1;
    }

    if (sResyncOn) n64net_resync_set_live(sNet, sResyncLive && sWindowOpen && !closing ? CbResyncCapture : NULL);
    memset(&cb, 0, sizeof(cb));
    cb.save = CbSave;
    cb.load = CbLoad;
    cb.advance = CbAdvance;
    cb.slot_count = SFNET_SLOTS;
    gRollbackResim = 1;
    depth = n64net_rollback_frame(sNet, (uint32_t) tick, &cb);
    gRollbackResim = 0;

    if (closing) {
        n64net_input_set_window(sNet, 0);
        sWindowOpen = 0;
    }
    if (depth > 0) {
        sRollbacks++;
        sRollbackTicks += (unsigned) depth;
        if ((unsigned) depth > sMaxDepth) sMaxDepth = (unsigned) depth;
    } else if (depth < 0) {
        NetLog("rollback needed a state older than the snapshot ring");
    }

    sTickHash[tick % SFNET_HASH_RING] = ReplayCheck_StateHash();
    sTickHashValid[tick % SFNET_HASH_RING] = tick;

    /* sync checks on confirmed states: the state before tick t is final once inputs up to t - 1 are confirmed */
    confirmed = n64net_input_confirmed_tick(sNet);
    if (confirmed != UINT32_MAX) {
        /* the state after tick c is final once inputs up to c are confirmed */
        ReplayCheck_TickFinal((int) confirmed < tick - 1 ? (int) confirmed : tick - 1);
        for (t = sLastSyncRecorded + 1; t <= (int) confirmed + 1 && t <= tick; t++) {
            if (t % SFNET_SYNC_EVERY == 0 && sTickHashValid[t % SFNET_HASH_RING] == t) {
                unsigned long long h = sTickHash[t % SFNET_HASH_RING];
                n64net_sync_record(sNet, (u32) t, 0, (u32) (h ^ (h >> 32)));
            }
            sLastSyncRecorded = t;
        }
    }
}

static void CbResyncSave(void* user, uint8_t* out) {
    (void) user;
    Snapshot_ResyncSave(out);
}

static void CbResyncLoad(void* user, const uint8_t* in) {
    (void) user;
    sResyncLoaded = Snapshot_ResyncLoad(in);
    /* the state is of this tick now (live: the hold tick, the driver replays from there) */
    ReplayCheck_SetTick((int) n64net_rollback_callback_tick(sNet));
}

static void CbResyncCapture(void* user) {
    (void) user;
    Snapshot_ResyncCapture();
}

/* After a tick (the state = before tick `tick`): every machine holds at the host's tick while the host's state
 * comes over (n64net_resync_hold). A rollback that comes in meanwhile is replayed first. */
void SfNet_ResyncPoint(void) {
    const int tick = ReplayCheck_GetTick();
    unsigned long long start = 0;
    uint32_t tmp;
    if (!sResyncOn || !sActive || sOffline) {
        return;
    }
    sResyncLoaded = 0;
    while (n64net_resync_hold(sNet, (uint32_t) tick)) {
        if (!start) {
            start = NowUsecs();
            NetLog("tick %d: holding for the resync", tick);
        }
        Poll();
        n64net_input_resend(sNet);
        if (sRollback && n64net_peek_rollback(sNet, &tmp)) {
            SfNet_RollbackPoint();
            continue;
        }
        if (PeerGone()) {
            GoOffline();
            return;
        }
        usleep(300);
    }
    if (start) {
        sStallUsecs += NowUsecs() - start;
        NetLog("tick %d: resync hold over after %.2f s%s", tick, (double) (NowUsecs() - start) / 1e6,
               sResyncLoaded ? " (the host's state is loaded)" : "");
        if (sResyncLoaded && sRollback) {
            SfNet_RollbackPoint(); /* saves the loaded state (the driver dropped the old timeline's) */
        }
    }
}

int SfNet_TimeSyncSkip(void) {
    if (!sActive || sOffline || !sRollback || !sWindowOpen) {
        return 0;
    }
    Poll();
    if (n64net_timesync_should_skip(sNet)) {
        sSkips++;
        return 1;
    }
    return 0;
}

/* This app went to the background (iOS) or came back: the other player waits without a limit meanwhile. The game
 * doesn't tick while away (Game.cpp), so no input says "back" by accident. */
void SfNet_SetAway(int away) {
    static int sent = 0;
    int i;
    if (!sActive || sOffline || !sNet) {
        return;
    }
    if (away != sent) {
        sent = away;
        for (i = 0; i < 3; i++) {
            n64net_input_set_away(sNet, away);
        }
        NetLog("%s", away ? "away (app in the background), the game waits" : "back");
    }
    if (away) {
        Poll();
        if (sPeerLeft) {
            GoOffline();
        }
    }
}
