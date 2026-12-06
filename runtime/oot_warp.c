// Map changes and the hero's position on request, for test runs at the places players show (OoT 1.1.1, main build
// e0f3ccfa), and the hero's place in the log and the problem report.
//
// REKARINA_WARP_AT=<seconds>:<what>[;<seconds>:<what>...] sends the hero to each place when the game has run that many
// seconds (counted from the first pad read). <what> is one of
//   <place>                   a named place: forest, field, market, castle, village, the tour's (places[] below)
//   <map>/<point>[/<event>]   a map, a start position in it and the event that plays on arrival, with the game's own
//                             names; without the event, the one the game's own entrances to that point play (the place
//                             list below), else the plain one. The event "carrier" (or a point no entrance leads to)
//                             arrives with no event of its own, as a warp of the game's does (see warp_carrier).
//   <map>                     the point of the map most entrances lead to (the place list)
//   list                      logs every map of the place list with its points
// and any of the first three may end in @x,y,z[,yaw]: then the hero arrives at the map's point nearest to x, y, z and
// is put at x, y, z once he stands there, facing yaw degrees (his front is (sin yaw, cos yaw) in x and z), with the
// camera put behind him. "@x,y,z[,yaw]" alone puts him there in the map he is in. A request the game is not ready for
// (an event playing, a map loading) is asked again each second, for two minutes.
//
// The place list is warp-places.txt beside the game (REKARINA_WARP_PLACES=<file> names another), written from the
// player's own dump by tools/oot_places.py: every map, every start position in it with its position and facing, and
// the arrival event the game's entrances to it play. Nothing of it is in the sources. A warp says why it lands
// elsewhere: the map loaded is compared with the one asked, and the line names what may have decided it (a point no
// entrance leads to, the time of day, the age).
//
// The log has the hero's place at every arrival and every 60 s ("place: <map> at x y z facing f ..." with the line to
// paste into REKARINA_WARP_AT), the problem report has the latest one (report.c), and the menu's Advanced page logs it
// on a button and copies it (ui/menu.cpp).
//
// The game changes maps through an event: an entrance asks the event manager for "Dm_SY_BancChangeGo" with the next
// map (a "banc"), the start position in it and the event that plays on arrival, and the sequence loads the map when
// that event ends. This file makes the same request: it builds the game's event request argument on the calling
// thread's stack with the game's own constructor, fills in the event's name and its four arguments, hands it to the
// event manager, and releases the argument's two actor links as the game's callers do.
//
// How the game does this (the event, its arguments, the layout of the request argument, the singletons and the
// functions involved, the names of the maps and their start positions, the hero's controller and its change of
// position, the game camera's view, the carrier warp) was worked out by the Hookshot project (github.com/NotRexed/Hookshot,
// host/hos_main.c "Cross-map teleport" and its cheats, GPL-3.0). Nothing of its code is here: it was read for what the
// game does, and the addresses below were placed in our layout by hand (Hookshot loads main 0x20000 higher: its
// f_80d99f10 is main+0xd79f10 here, checked on the callers that reserve the argument's 0x1b20 bytes of stack).
//
// Called from the pad read (ov_input.c npad_states), which the game makes on its main thread once or more a frame,
// before the frame's actors update; every call into the game saves and restores the whole register file, since the pad
// read's own result is already in x0.
#ifdef GAME_OOT
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "cpu.h"
#include "host.h"
#include "input_map.h"
#include "nvn_api.h"
#include "platform/platform.h"
#include "report.h"
#include "sysinfo.h"

void *rt_patch_page(void);
void boot_shots_window(uint64_t first, uint64_t count, uint64_t step);   // boot.c
void gfx_window_request_close(void);   // ui/menu.h: as the window's close button
void gfx_window_request_restart(void);   // ui/menu.h: the same, then the game starts again
extern volatile int32_t fs_save_hold;   // fs_host.c: the game's saves are not written while set

// oot_fps.c (with the patch set daytime): the game's time of day in seconds since midnight; -1 not known.
__attribute__((weak)) int oot_day_seconds(void) { return -1; }

enum {
    EVENT_MGR_SLOT = 0x4c7e090,   // main+: -> holder -> the event manager
    GAME_DATA_SLOT = 0x4c7e180,   // main+: -> holder -> the game data manager
    FN_GAME_DATA_BOOL = 0x20d9c0, // (manager, bool *out, name hash) -> found
    FN_GAME_DATA_TEXT = 0xcb0ea0, // (manager, const char **out, name hash) -> found: a String64 value
    // (manager, int32_t *out, name hash) -> found: a 32-bit integer. The manager keeps one table per value type, 0xc0
    // apart from +0x10 (booleans the first, String64 the ninth); this is the getter of the second, whose records hold
    // the value at +0; its code is the bool getter's with that table and a 32-bit store (main+0xb2a480 is a copy).
    FN_GAME_DATA_INT = 0x837070,
    FN_GAME_DATA_SET_TEXT = 0xd24e50,   // (manager, const char **value, name hash): queues a String64 write
    FN_GAME_DATA_SET_BOOL = 0x682b20,   // (manager, value, name hash): queues a bool write, the save's copy too
    FN_ARG_MAKE = 0xd79f10,       // (arg): the request argument's constructor
    FN_EVENT_REQUEST = 0xd7a820,  // (event manager, arg) -> nonzero when taken
    FN_LINK_RELEASE = 0x20b6f0,   // (link): an actor link's release
    LINK_VTABLE = 0x4974b20,      // main+: what the game's callers store in a link before releasing it
    ARG_BYTES = 0x1b20,           // the request argument
    ARG_EVENT_NAME = 6800,        // arg+: -> the name's buffer; +8 its capacity
    ARG_LINK_A = 0x1968, ARG_LINK_B = 0x1950,
    ENTRY_BYTES = 200,            // one argument: +0 type (1 string pointer, 4 bool), +8 -> name buffer, +16 its
                                  // capacity, +152 the value; the array at arg+8, its capacity at arg+0, count arg+16
    EVENT_PLAYING = 104,          // event manager+: nonzero while an event plays
    TEXT_QUEUE_CAP = 1584, TEXT_QUEUE_COUNT = 1600,   // game data manager+: its queue of String64 writes
    STRINGS_AT = 0x800,           // the patch page from here: the strings the event reads after the request
    // The hero: the actor manager (main+0x4c7e0d0 -> holder -> manager, vtable main+0x4bdfe68) names the player object
    // at +0x470 (vtable main+0x4b49698), which names the hero's actor at +0x18 (runtime/oot_dash.c player_hero).
    ACTORS_SLOT = 0x4c7e0d0, ACTORS_CLASS = 0x4bdfe68, PLAYER_CLASS = 0x4b49698, PLAYER_AT = 0x470, ACTOR_AT = 0x18,
    HERO_CLASS = 0x4b25e18,       // the actor's vtable, as the hero's movement update (main+0x2c215e0) sees it
    // The actor's place: its position x, y, z at +0x31c and its rotation, three rows of three floats at +0x328, as the
    // movement update copies them into the hero's matrix (main+0x2c21748); +0x330 and +0x348 hold the sine and the
    // cosine of the facing.
    HERO_POS = 0x31c, HERO_SIN = 0x330, HERO_COS = 0x348,
    // The actor's character controller: actor +0x270, then +80, +32, +16, +8; its vtable main+0x4c34f10 holds at +0xe8
    // the game's change of its position (main+0x6b2530: (controller, const float xyz[3]); it keeps the body's rotation).
    HERO_PARTS = 0x270, CONTROLLER_CLASS = 0x4c34f10, CONTROLLER_MOVE_SLOT = 0xe8, FN_CONTROLLER_MOVE = 0x6b2530,
    // The game camera: main+0x4c86bc0 -> holder -> manager, +32 the camera count, +40 -> the cameras, the first's +120
    // its view (vtable main+0x4bf8a88), whose +8 and +16 are the x and z of the camera's right.
    CAMERAS_SLOT = 0x4c86bc0, VIEW_CLASS = 0x4bf8a88,
};
#define HASH_IS_CHILD 0xcea220d3u         // "Sequence_IsChildhood"
#define HASH_IS_LOADING 0xef2b60c2u       // "Sequence_IsLoadingBanc"
#define HASH_CURRENT_MAP 0x1d6189dau      // "Sequence_CurrentBanc"
#define HASH_RESERVED_MAP 0xee27bf71u     // "Sequence_ReservedNextBanc"
#define HASH_RESERVED_START 0x0b570ab2u   // "Sequence_ReservedNextStartPosName"
#define HASH_LIFE 0x31ab5580u             // "PlayerStatus.Life" (32-bit integers, as another port reads them)
#define HASH_MAX_LIFE 0xfbe01da1u         // "PlayerStatus.MaxLife"
#define DEG (180.0f / 3.14159265f)

// The game's own names of the maps, start positions and arrival events are kept here with every letter moved 13 places
// in the alphabet, so the sources name no place of the game; places_init turns them back once.
typedef struct { const char *name, *banc[2], *start, *boot; } Place;   // banc: adult, child
static Place places[] = {
    {"forest", {"XbxvevSberfg_Nqhyg", "XbxvevSberfg_Puvyq"}, "YbfgJbbqOevqtr_SebagBsUlehyrSvryq", "Qz_FL_OnapPunatrNeevir"},
    // outside the Market's drawbridge, the open field ahead (the start in front of the woods bridge is in a gully)
    {"field", {"UlehyrSvryq_Nqhyg", "UlehyrSvryq_Puvyq"}, "UlehyrSvryq_SebagBsZnexrg", "Qz_FL_OnapPunatrNeevir"},
    {"market", {"Znexrg_Nqhyg", "Znexrg_Puvyq"}, "Znexrg_Ragenapr", "Qz_FL_OnapPunatrNeevir_Znexrg_02"},
    {"castle", {"UlehyrPnfgyr", "UlehyrPnfgyr"}, "UlehyrPnfgyr_Ragenapr", "Qz_FL_OnapPunatrNeevir_UlehyrPnfgyr_01"},
    {"village", {"XnxnevxbIvyyntr_Nqhyg", "XnxnevxbIvyyntr_Puvyq"}, "XnxnevxbIvyyntr_Ragenapr",
     "Qz_FL_OnapPunatrNeevir_XnxnevxbIvyyntr_01"},
    // For the location tour (every map the game has, for the correctness runs): the forest from the woods' side (the
    // bridge start above plays a scene that holds the later warps), the other outdoor maps, the dungeons in the order
    // the game reaches them, the side dungeons, then the boss rooms in the same order. A child save sent to a map of
    // the grown-up part gets the one map there is.
    {"forest2", {"XbxvevSberfg_Nqhyg", "XbxvevSberfg_Puvyq"}, "XbxvevSberfg_SebagBsYbfgJbbq", "Qz_FL_OnapPunatrNeevir"},
    {"woods", {"YbfgJbbq_Nqhyg", "YbfgJbbq_Puvyq"}, "YbfgJbbq_Ragenapr", "Qz_FL_OnapPunatrNeevir"},
    {"meadow", {"FnperqSberfgZrnqbj_Nqhyg", "FnperqSberfgZrnqbj_Puvyq"}, "FnperqSberfgZrnqbj_SebagBsYbfgJbbq", "Qz_FL_OnapPunatrNeevir"},
    {"graveyard", {"Tenirlneq_Nqhyg", "Tenirlneq_Puvyq"}, "TenirLneq_XnxnevxbFvqr", "Qz_FL_OnapPunatrNeevir"},
    {"trail", {"QrnguZbhagnvaGenvy_Nqhyg", "QrnguZbhagnvaGenvy_Puvyq"}, "ZbhagnvaGenvy_XnxnevxbFvqr", "Qz_FL_OnapPunatrNeevir"},
    {"city", {"TbebaPvgl_Nqhyg", "TbebaPvgl_Puvyq"}, "TbebaPvgl_ZbhagnvaGenvyFvqr", "Qz_FL_OnapPunatrNeevir"},
    {"crater", {"QrnguZbhagnvaPengre_Nqhyg", "QrnguZbhagnvaPengre_Puvyq"}, "Pengre_ZbhagnvaGenvyFvqr", "Qz_FL_OnapPunatrNeevir"},
    {"river", {"MbenEvire_Nqhyg", "MbenEvire_Puvyq"}, "MbenEvire_SebzMbenQbznva", "Qz_FL_OnapPunatrNeevir"},
    {"domain", {"MbenQbznva_Nqhyg", "MbenQbznva_Puvyq"}, "MbenQbznva_SebzMbenEvire", "Qz_FL_OnapPunatrNeevir"},
    {"fountain", {"MbenSbhagnva_Nqhyg", "MbenSbhagnva_Puvyq"}, "MbenSbhagnva_SebzMbenQbznva", "Qz_FL_OnapPunatrNeevir"},
    {"lake", {"UlehyrSvryq_Nqhyg", "UlehyrSvryq_Puvyq"}, "YnxrUlyvn_SebzTrehqbInyyrl", "Qz_FL_OnapPunatrNeevir"},
    {"valley", {"TrehqbInyyrl_Nqhyg", "TrehqbInyyrl_Puvyq"}, "TrehqbInyyrl_Ragenapr", "Qz_FL_OnapPunatrNeevir"},
    {"fortress", {"TrehqbSbegerff_Nqhyg", "TrehqbSbegerff_Nqhyg"}, "TrehqbSbegerff_SebzTrehqbInyyrl", "Qz_FL_OnapPunatrNeevir"},
    {"wasteland", {"UbhagrqJnfgrynaq_Nqhyg", "UbhagrqJnfgrynaq_Puvyq"}, "UbhagrqJnfgrynaq_SebzQrfregPbybffhf", "Qz_FL_OnapPunatrNeevir"},
    {"desert", {"QrfregPbybffhf_Nqhyg", "QrfregPbybffhf_Puvyq"}, "QrfregPbybffhf_SebzUbhagrqJnfgrynaq", "Qz_FL_OnapPunatrNeevir"},
    {"dungeon1", {"VafvqrGurQrxhGerr", "VafvqrGurQrxhGerr"}, "Ragenapr", "Qz_FL_OnapPunatrNeevir"},
    {"dungeon2", {"QbqbatbPnirea", "QbqbatbPnirea"}, "QbqbatbPnirea_ZbhagnvaGenvyFvqr", "Qz_FL_OnapPunatrNeevir"},
    {"dungeon3", {"VafvqrWnohWnohOryyl", "VafvqrWnohWnohOryyl"}, "VafvqrWnohWnohOryyl_SebzMbenSbhagnva", "Qz_FL_OnapPunatrNeevir"},
    {"dungeon4", {"SberfgGrzcyr", "SberfgGrzcyr"}, "SberfgGrzcyr", "Qz_FL_OnapPunatrNeevir"},
    {"dungeon5", {"SverGrzcyr", "SverGrzcyr"}, "SverGrzcyr", "Qz_FL_OnapPunatrNeevir"},
    {"dungeon6", {"JngreGrzcyr", "JngreGrzcyr"}, "JngreGrzcyr_SebzYnxrUlyvn", "Qz_FL_OnapPunatrNeevir"},
    {"dungeon7", {"FunqbjGrzcyr", "FunqbjGrzcyr"}, "Ragenapr", "Qz_FL_OnapPunatrNeevir"},
    {"dungeon8", {"FcvevgGrzcyr", "FcvevgGrzcyr"}, "FcvevgGrzcyr_Ragenapr", "Qz_FL_OnapPunatrNeevir"},
    {"well", {"ObggbzBsGurJryy", "ObggbzBsGurJryy"}, "Jryy_XnxnevxbFvqr", "Qz_FL_OnapPunatrNeevir"},
    {"cave", {"VprPnirea", "VprPnirea"}, "VprPnirea_SebzMbenSbhagnva", "Qz_FL_OnapPunatrNeevir"},
    {"training", {"TrehqbGenvavatTebhaq", "TrehqbGenvavatTebhaq"}, "TrehqbGenvavatTebhaq_SebzTrehqbSbegerff", "Qz_FL_OnapPunatrNeevir"},
    {"tower", {"TnabaPnfgyr", "TnabaPnfgyr"}, "TnabaPnfgyrRagenapr", "Qz_FL_OnapPunatrNeevir"},
    {"towerin", {"VafvqrTnabaPnfgyr", "VafvqrTnabaPnfgyr"}, "Ragenapr", "Qz_FL_OnapPunatrNeevir"},
    {"boss1", {"TbuznFgntr", "TbuznFgntr"}, "TbuznFgntr", "Qz_FL_OnapPunatrNeevir"},
    {"boss2", {"QbqbatbFgntr", "QbqbatbFgntr"}, "QbqbatbFgntr", "Qz_FL_OnapPunatrNeevir"},
    {"boss3", {"OnevanqrFgntr", "OnevanqrFgntr"}, "OnevanqrFgntr", "Qz_FL_OnapPunatrNeevir"},
    {"boss4", {"CunagbzTnabaFgntr", "CunagbzTnabaFgntr"}, "CunagbzTnabaFgntr", "Qz_FL_OnapPunatrNeevir"},
    {"boss5", {"IbyintvnFgntr", "IbyintvnFgntr"}, "IbyintvnFgntr", "Qz_FL_OnapPunatrNeevir"},
    {"boss6", {"ZbecunFgntr", "ZbecunFgntr"}, "ZbecunFgntr", "Qz_FL_OnapPunatrNeevir"},
    {"boss7", {"ObatbObatbFgntr", "ObatbObatbFgntr"}, "ObatbObatbFgntr", "Qz_FL_OnapPunatrNeevir"},
    {"boss8", {"GjvaebinFgntr", "GjvaebinFgntr"}, "GjvaebinFgntr", "Qz_FL_OnapPunatrNeevir"},
    {"boss9", {"TnabaqbesFgntr", "TnabaqbesFgntr"}, "TnabaqbesFgntr", "Qz_FL_OnapPunatrNeevir"},
    {"boss10", {"TnabaFgntr", "TnabaFgntr"}, "TnabaFgntr", "Qz_FL_OnapPunatrNeevir"},
    {"mini1", {"QnexYvaxFgntr", "QnexYvaxFgntr"}, "QnexYvaxFgntr", "Qz_FL_OnapPunatrNeevir"},
};
static const char PLAIN_ARRIVAL[] = "Qz_FL_OnapPunatrNeevir", LEAVE_EVENT[] = "Qz_FL_OnapPunatrTb",
                  CARRIER_EVENT[] = "QrsnhygCneragRirag";
static const char *plain_arrival, *leave_event, *carrier_event;

static const char *letters_back(const char *t) {
    char *d = strdup(t);
    if (!d) rt_fatal("warp: out of memory");
    for (char *q = d; *q; q++) {
        if ((*q >= 'a' && *q <= 'm') || (*q >= 'A' && *q <= 'M')) *q += 13;
        else if ((*q >= 'n' && *q <= 'z') || (*q >= 'N' && *q <= 'Z')) *q -= 13;
    }
    return d;
}

static void places_init(void) {
    static int done;
    if (done) return;
    done = 1;
    for (size_t i = 0; i < sizeof places / sizeof places[0]; i++) {
        Place *pl = &places[i];
        pl->banc[0] = letters_back(pl->banc[0]), pl->banc[1] = letters_back(pl->banc[1]);
        pl->start = letters_back(pl->start), pl->boot = letters_back(pl->boot);
    }
    plain_arrival = letters_back(PLAIN_ARRIVAL), leave_event = letters_back(LEAVE_EVENT);
    carrier_event = letters_back(CARRIER_EVENT);
}

// Reads of memory the code made (the argument, the patch page) ...
static uint64_t rd64(uint64_t a) { uint64_t v; memcpy(&v, (void *)(uintptr_t)a, 8); return v; }
static uint32_t rd32(uint64_t a) { uint32_t v; memcpy(&v, (void *)(uintptr_t)a, 4); return v; }
static void wr64(uint64_t a, uint64_t v) { memcpy((void *)(uintptr_t)a, &v, 8); }
static void wr32(uint64_t a, uint32_t v) { memcpy((void *)(uintptr_t)a, &v, 4); }
// ... and of the game's own objects, which give 0 for a pointer that is stale or not mapped (a map change frees them).
static uint64_t g64(uint64_t a) {
    uint64_t v = 0;
    return a >= 0x10000 && a < RT_ADDRESS_LIMIT && !(a & 7) && plat_mem_read(a, &v, 8) ? v : 0;
}
static int gf(uint64_t a, float *out, int n) {
    return a >= 0x10000 && a < RT_ADDRESS_LIMIT && !(a & 3) && plat_mem_read(a, out, 4u * (unsigned)n);
}

static uint64_t singleton(uint64_t base, uint64_t slot) { return g64(g64(base + slot)); }

// A game data flag by its name's hash: 1 found (and *value), 0 not there.
static int game_flag(Cpu *c, uint64_t base, uint32_t hash, int *value) {
    uint64_t mgr = singleton(base, GAME_DATA_SLOT);
    if (!mgr) return 0;
    Cpu saved = *c;
    uint64_t out = (c->sp - 0x40) & ~0xfull;
    wr64(out, 0);
    c->sp = out;
    int found = (int)(rt_call(c, base + FN_GAME_DATA_BOOL, 3, mgr, out, (uint64_t)hash) & 1);
    *value = *(uint8_t *)(uintptr_t)out & 1;
    *c = saved;
    return found;
}

// A game data 32-bit integer by its name's hash: 1 found (and *value), 0 not there.
static int game_int(Cpu *c, uint64_t base, uint32_t hash, int *value) {
    uint64_t mgr = singleton(base, GAME_DATA_SLOT);
    if (!mgr) return 0;
    Cpu saved = *c;
    uint64_t out = (c->sp - 0x40) & ~0xfull;
    wr64(out, 0);
    c->sp = out;
    int found = (int)(rt_call(c, base + FN_GAME_DATA_INT, 3, mgr, out, (uint64_t)hash) & 1);
    *value = (int)rd32(out);
    *c = saved;
    return found;
}

// A game data text (a String64) by its name's hash into buf: 1 found, 0 not there (buf empty).
static int game_text(Cpu *c, uint64_t base, uint32_t hash, char *buf, size_t n) {
    buf[0] = 0;
    uint64_t mgr = singleton(base, GAME_DATA_SLOT);
    if (!mgr || n < 2) return 0;
    Cpu saved = *c;
    uint64_t out = (c->sp - 0x40) & ~0xfull;
    wr64(out, 0);
    c->sp = out;
    int found = (int)(rt_call(c, base + FN_GAME_DATA_TEXT, 3, mgr, out, (uint64_t)hash) & 1);
    uint64_t text = rd64(out);
    *c = saved;
    if (!found || !text || text >= RT_ADDRESS_LIMIT) return 0;
    if (!plat_mem_read(text, buf, n - 1)) {   // the text near the end of its memory: a byte at a time
        size_t i = 0;
        for (char ch; i + 1 < n && plat_mem_read(text + i, &ch, 1) && ch; i++) buf[i] = ch;
        buf[i] = 0;
    }
    buf[n - 1] = 0;
    return 1;
}

static int busy(uint64_t base, Cpu *c) {   // an event plays or a map loads: no request now
    uint64_t events = singleton(base, EVENT_MGR_SLOT);
    int loading = 0;
    return !events || g64(events + EVENT_PLAYING) || (game_flag(c, base, HASH_IS_LOADING, &loading) && loading);
}

// ---- the hero

static uint64_t hero_actor(uint64_t base) {
    uint64_t actors = singleton(base, ACTORS_SLOT);
    if (g64(actors) != base + ACTORS_CLASS) return 0;
    uint64_t player = g64(actors + PLAYER_AT);
    return g64(player) == base + PLAYER_CLASS ? g64(player + ACTOR_AT) : 0;
}

// The hero's actor, 0 without one (oot_options.c damage_taken).
uint64_t oot_hero_actor(void) {
    const RtLoaded *m = ldr_module(0);
    return m ? hero_actor(m->base) : 0;
}

// The hero's rigid body: his character controller (actor +0x270, then +80, +32, +16, +8, as hero_put walks) holds it at
// +0x20 (oot_fps.c drive_target, which compares the body the physics drives with it). 0 without a hero.
uint64_t oot_hero_body(void) {
    const RtLoaded *m = ldr_module(0);
    static const unsigned chain[] = {80, 32, 16, 8, 32};
    uint64_t k = m ? hero_actor(m->base) : 0;
    k = k ? g64(k + HERO_PARTS) : 0;
    for (size_t i = 0; i < sizeof chain / sizeof *chain && k; i++) k = g64(k + chain[i]);
    return k;
}

// The hero's position and facing (degrees, his front (sin, cos) in x and z): 1, or 0 without a hero.
static int hero_pose(uint64_t base, float p[3], float *yaw) {
    static int said;
    uint64_t a = hero_actor(base);
    float s = 0, co = 0;
    if (!a || !gf(a + HERO_POS, p, 3) || !gf(a + HERO_SIN, &s, 1) || !gf(a + HERO_COS, &co, 1)) return 0;
    if (!isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2]) || !isfinite(s) || !isfinite(co)) return 0;
    if (!said && g64(a) != base + HERO_CLASS) {   // another class than the movement update's: say so once
        said = 1;
        rt_log("warp: the hero's actor has vtable main+%#llx, not main+%#x: the position read may be another object's",
               (unsigned long long)(g64(a) - base), HERO_CLASS);
    }
    *yaw = atan2f(s, co) * DEG;
    return 1;
}

// The camera's facing in the hero's convention, from the game camera's right; 1, or 0 without one.
static int camera_right(uint64_t base, float *rx, float *rz) {
    uint64_t mgr = singleton(base, CAMERAS_SLOT), cams = 0, view = 0;
    uint32_t n = 0;
    if (!mgr || !plat_mem_read(mgr + 32, &n, 4) || !n || !(cams = g64(mgr + 40)) || !(view = g64(g64(cams) + 120)) ||
        g64(view) != base + VIEW_CLASS)
        return 0;
    float x = 0, z = 0;
    if (!gf(view + 8, &x, 1) || !gf(view + 16, &z, 1)) return 0;
    float len = hypotf(x, z);
    if (!(len > 0.01f)) return 0;
    *rx = x / len, *rz = z / len;
    return 1;
}

static int camera_yaw(uint64_t base, float *yaw) {
    float rx, rz;
    if (!camera_right(base, &rx, &rz)) return 0;
    *yaw = atan2f(rz, -rx) * DEG;   // the camera's front is its right turned a quarter: (rz, -rx)
    return 1;
}

// Puts the hero at p through his character controller, as the game's own change of position does. 1 done; 0 no
// controller (no hero, a map change); -1 the controller is not of the class whose change this is.
static int hero_put(Cpu *c, uint64_t base, const float p[3]) {
    static const unsigned chain[] = {80, 32, 16, 8};
    uint64_t a = hero_actor(base), k = a ? g64(a + HERO_PARTS) : 0;
    for (size_t i = 0; i < sizeof chain / sizeof *chain && k; i++) k = g64(k + chain[i]);
    if (!k) return 0;
    uint64_t vt = g64(k);
    if (vt != base + CONTROLLER_CLASS || g64(vt + CONTROLLER_MOVE_SLOT) != base + FN_CONTROLLER_MOVE) return -1;
    Cpu saved = *c;
    uint64_t at = (c->sp - 0x40) & ~0xfull;
    float q[4] = {p[0], p[1], p[2], 0};
    memcpy((void *)(uintptr_t)at, q, sizeof q);
    c->sp = at;
    rt_call(c, base + FN_CONTROLLER_MOVE, 2, k, at);
    *c = saved;
    return 1;
}

// ---- the place list (tools/oot_places.py)

typedef struct { char map[64], point[64], arrive[96]; float x, y, z, yaw; int entrances; } ListPoint;
static ListPoint *list;
static int list_n, list_maps;
static char list_path[PLAT_PATH_MAX];

static void list_load(void) {
    static int done;
    if (done) return;
    done = 1;
    const char *e = cfg_get("REKARINA_WARP_PLACES");
    if (e && *e) snprintf(list_path, sizeof list_path, "%s", e);
    else if (plat_exe_path(list_path, sizeof list_path) && plat_last_sep(list_path))
        snprintf(plat_last_sep(list_path) + 1, sizeof list_path - (size_t)(plat_last_sep(list_path) + 1 - list_path),
                 "warp-places.txt");
    FILE *f = list_path[0] ? fopen(list_path, "r") : NULL;
    if (!f) {
        rt_log("warp: no place list at %s (tools/oot_places.py writes it from the dump): named places and "
               "<map>/<point>/<event> only", list_path[0] ? list_path : "the game's folder");
        return;
    }
    char line[512], last[64] = "";
    int cap = 0;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        ListPoint p = {0};
        char point[64], arrive[96];
        if (sscanf(line, "%63[^\t]\t%63[^\t]\t%f\t%f\t%f\t%f\t%95[^\t]\t%d", p.map, point, &p.x, &p.y, &p.z, &p.yaw,
                   arrive, &p.entrances) != 8)
            continue;
        snprintf(p.point, sizeof p.point, "%s", strcmp(point, "-") ? point : "");
        snprintf(p.arrive, sizeof p.arrive, "%s", strcmp(arrive, "-") ? arrive : "");
        if (list_n == cap) {
            cap = cap ? cap * 2 : 512;
            ListPoint *grown = realloc(list, (size_t)cap * sizeof *list);
            if (!grown) break;
            list = grown;
        }
        list[list_n++] = p;
        if (strcmp(last, p.map)) list_maps++, snprintf(last, sizeof last, "%s", p.map);
    }
    fclose(f);
    rt_log("warp: place list %s: %d maps, %d arrival points", list_path, list_maps, list_n);
}

static int list_has_map(const char *map) {
    for (int i = 0; i < list_n; i++)
        if (!strcmp(list[i].map, map)) return 1;
    return 0;
}

static const ListPoint *list_find(const char *map, const char *point) {
    for (int i = 0; i < list_n; i++)
        if (!strcmp(list[i].map, map) && !strcmp(list[i].point, point)) return &list[i];
    return NULL;
}

// The map's point nearest to p (with p NULL: the one most entrances lead to), points some entrance leads to first.
static const ListPoint *list_pick(const char *map, const float *p) {
    const ListPoint *best = NULL;
    float best_d = 0;
    for (int pass = 0; pass < 2 && !best; pass++)
        for (int i = 0; i < list_n; i++) {
            const ListPoint *q = &list[i];
            if (strcmp(q->map, map) || (!pass && !q->entrances)) continue;
            float d = p ? (q->x - p[0]) * (q->x - p[0]) + (q->y - p[1]) * (q->y - p[1]) + (q->z - p[2]) * (q->z - p[2])
                        : -(float)q->entrances;
            if (!best || d < best_d) best = q, best_d = d;
        }
    return best;
}

static void list_log(void) {
    list_load();
    rt_log("warp: named places:");
    for (size_t i = 0; i < sizeof places / sizeof *places; i++)
        rt_log("warp:   %-10s %s / %s at %s", places[i].name, places[i].banc[1], places[i].banc[0], places[i].start);
    char line[1024];
    for (int i = 0; i < list_n;) {
        int j = i, at = snprintf(line, sizeof line, "warp: %s:", list[i].map);
        for (; j < list_n && !strcmp(list[j].map, list[i].map); j++)
            if (at > 0 && (size_t)at < sizeof line)
                at += snprintf(line + at, sizeof line - (size_t)at, " %s%s", list[j].point[0] ? list[j].point : "-",
                               list[j].entrances ? "" : "*");
        rt_log("%s", line);
        i = j;
    }
    if (list_n) rt_log("warp: (* no entrance leads to the point: it is reached with the carrier, see oot_warp.c)");
}

// ---- the map change request

static int add_argument(uint64_t arg, const char *name, uint32_t type, uint64_t value) {
    uint32_t capacity = rd32(arg), count = rd32(arg + 16);
    if (count >= capacity) return 0;
    uint64_t entry = rd64(arg + 8) + (uint64_t)count * ENTRY_BYTES, buf = rd64(entry + 8);
    size_t n = strlen(name) + 1;
    if (!buf || n > rd32(entry + 16)) return 0;
    memcpy((void *)(uintptr_t)buf, name, n);
    if (type == 4) *(uint8_t *)(uintptr_t)(entry + 152) = (uint8_t)(value & 1);
    else wr64(entry + 152, value);
    wr32(entry, type);
    wr32(arg + 16, count + 1);
    return 1;
}

// REKARINA_WARP_TRACE=1 logs each step of a request before it is taken, to find where one stops (a warp asked from
// inside a dungeon hung the game with no line logged).
static void step(const char *what) {
    static int on = -1;
    if (on < 0) on = cfg_get("REKARINA_WARP_TRACE") != NULL;
    if (on) rt_log("warp: step: %s", what);
}

// The map change to map at start with the arrival event boot; boot NULL: the carrier, the game's own warp's way for a
// point no entrance leads to (an event with no arrival of its own; once it is taken, the next map and start position
// are queued as the game data's reserved ones, which the sequence loads when the event ends: Hookshot's finding).
// 1 sent and taken, 0 the game is not ready (ask again), -1 it cannot be done.
static int warp(Cpu *c, uint64_t base, const char *label, const char *map, const char *start, const char *boot) {
    step("start");
    uint8_t *page = rt_patch_page();
    if (!page) return -1;
    uint64_t events = singleton(base, EVENT_MGR_SLOT);
    if (!events || g64(events + EVENT_PLAYING)) return 0;
    int loading = 0;
    step("the loading flag");
    if (game_flag(c, base, HASH_IS_LOADING, &loading) && loading) return 0;
    uint64_t mgr = singleton(base, GAME_DATA_SLOT);
    if (!boot) {   // the carrier: room for the two reserved texts in the game data's queue
        int32_t cap = 0, count = 0;
        if (!mgr || !plat_mem_read(mgr + TEXT_QUEUE_CAP, &cap, 4) || !plat_mem_read(mgr + TEXT_QUEUE_COUNT, &count, 4) ||
            cap <= 0 || (count & 0xfffff) + 2 > cap)
            return 0;
    }

    char *strings = (char *)page + STRINGS_AT;   // read by the event after this returns: memory that stays
    memset(strings, 0, 400);
    snprintf(strings, 128, "%s", map);
    snprintf(strings + 128, 128, "%s", start);
    snprintf(strings + 256, 128, "%s", boot ? boot : "");
    uint64_t at = (uint64_t)(uintptr_t)strings;

    Cpu saved = *c;
    uint64_t arg = (c->sp - ARG_BYTES - 0x100) & ~0xfull;
    c->sp = arg;
    step("the argument's constructor");
    rt_call(c, base + FN_ARG_MAKE, 1, arg);
    const char *event = boot ? leave_event : carrier_event;
    uint64_t name = rd64(arg + ARG_EVENT_NAME);
    int ok = name && strlen(event) + 1 <= rd32(arg + ARG_EVENT_NAME + 8);
    if (ok) memcpy((void *)(uintptr_t)name, event, strlen(event) + 1);
    if (boot)
        ok = ok && add_argument(arg, "NextBanc", 1, at) && add_argument(arg, "NextStartPos", 1, at + 128) &&
             add_argument(arg, "BootEventName", 1, at + 256) && add_argument(arg, "IsCheckAir", 4, 0);
    uint64_t taken = 0;
    if (ok) {
        c->sp = arg;
        step("the event request");
        taken = rt_call(c, base + FN_EVENT_REQUEST, 2, events, arg);
    }
    step("the links' release");
    static const uint32_t links[] = {ARG_LINK_A, ARG_LINK_B};
    for (int i = 0; i < 2; i++) {
        wr64(arg + links[i], base + LINK_VTABLE);
        c->sp = arg;
        rt_call(c, base + FN_LINK_RELEASE, 1, arg + links[i]);
    }
    *c = saved;
    if (!boot && ok && (taken & 1)) {   // the reserved map and start, through the game's own setter of a String64
        step("the reserved map and start");
        wr64(at + 384, at), wr64(at + 392, at + 128);
        static const uint32_t hashes[2] = {HASH_RESERVED_MAP, HASH_RESERVED_START};
        for (int i = 0; i < 2; i++) {
            c->sp = (saved.sp - 0x200) & ~0xfull;
            rt_call(c, base + FN_GAME_DATA_SET_TEXT, 3, mgr, at + 384 + 8 * (uint64_t)i, (uint64_t)hashes[i]);
            *c = saved;
        }
    }
    rt_log("warp: frame %llu: %s (%s at %s, %s %s): %s, the event manager answered %#llx",
           (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), label, map, start[0] ? start : "-",
           boot ? "arrival" : "by the carrier, no arrival event", boot ? boot : "", ok ? "asked" : "the request could not be built",
           (unsigned long long)taken);
    return ok ? (taken ? 1 : 0) : -1;
}

// ---- the plan

typedef struct {
    double at;
    char text[160];                      // the request as given
    const Place *named;                  // a named place
    char map[64], start[64], boot[96];   // a spelled place; map alone: the list picks the point
    int has_start, list, pos_set, yaw_set;
    float pos[3], yaw;
} Plan;

enum { PLAN_MAX = 64 };
static Plan plan[PLAN_MAX];
static int plan_n = -1, plan_next;
static int warps_made;

static int bench_wanted(void);   // below
#define BENCH_PLAN "0:field;0:market;0:forest2;0:village"

static void plan_parse(void) {
    plan_n = 0;
    const char *e = cfg_get("REKARINA_WARP_AT");
    if ((!e || !*e) && bench_wanted()) e = BENCH_PLAN;
    if (!e || !*e) return;
    places_init();
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", e);
    for (char *save = NULL, *tok = strtok_r(buf, ";", &save); tok && plan_n < PLAN_MAX; tok = strtok_r(NULL, ";", &save)) {
        char *colon = strchr(tok, ':');
        if (!colon) continue;
        *colon = 0;
        Plan *p = &plan[plan_n];
        memset(p, 0, sizeof *p);
        p->at = atof(tok);
        char *what = colon + 1, *pos = strchr(what, '@');
        snprintf(p->text, sizeof p->text, "%s", what);
        if (pos) {
            *pos++ = 0;
            float v[4] = {0};
            int k = sscanf(pos, "%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3]);
            if (k < 3) {
                rt_log("warp: \"%s\": the position needs x,y,z[,yaw]: left out", p->text);
                continue;
            }
            memcpy(p->pos, v, sizeof p->pos);
            p->pos_set = 1, p->yaw_set = k >= 4, p->yaw = v[3];
        }
        if (!strcmp(what, "list")) {
            p->list = 1;
        } else if (*what) {
            for (size_t i = 0; i < sizeof places / sizeof *places && !p->named; i++)
                if (!strcmp(what, places[i].name)) p->named = &places[i];
            if (!p->named) {
                char *start = strchr(what, '/'), *boot = start ? strchr(start + 1, '/') : NULL;
                if (start) *start++ = 0, p->has_start = 1;
                if (boot) *boot++ = 0;
                snprintf(p->map, sizeof p->map, "%s", what);
                snprintf(p->start, sizeof p->start, "%s", start && strcmp(start, "-") ? start : "");
                snprintf(p->boot, sizeof p->boot, "%s", boot ? boot : "");
            }
        } else if (!p->pos_set) {
            continue;
        }
        plan_n++;
    }
    rt_log("warp: %d requests planned (REKARINA_WARP_AT=%s)", plan_n, e);
}

// When a spot is asked (@x,y,z) the hero is put there after the arrival, so the entrance's own arrival event is not
// needed, and one that plays a story scene (some entrances of the place list have one) holds the run in that scene: a
// tour stood 90 s in a scene at the woods' entrance and its arm was void (2026-11-24). Such an event gives way to the
// carrier, which arrives with no event of its own; the plain arrival and its variants stay. An event named in the
// request stays as asked.
static void spot_event(char boot[96]) {
    places_init();   // (plain_arrival)
    if (boot[0] && strncmp(boot, plain_arrival, strlen(plain_arrival))) boot[0] = 0;
}

// The map, start and arrival event of plan entry p for an age (child 1); boot "" left for the carrier. 1, or 0 it
// cannot be done (*why says so).
static int plan_resolve(const Plan *p, int child, char map[64], char start[64], char boot[96], char *why, size_t n) {
    list_load();
    why[0] = 0;
    if (p->named) {
        snprintf(map, 64, "%s", p->named->banc[child]);
        snprintf(start, 64, "%s", p->named->start);
        snprintf(boot, 96, "%s", p->named->boot);
        const ListPoint *q = p->pos_set ? list_pick(map, p->pos) : NULL;
        if (q) snprintf(start, 64, "%s", q->point), snprintf(boot, 96, "%s", q->arrive), spot_event(boot);   // "": the carrier
        return 1;
    }
    snprintf(map, 64, "%s", p->map);
    if (!p->has_start) {
        const ListPoint *q = list_pick(map, p->pos_set ? p->pos : NULL);
        if (!q) {
            snprintf(why, n, list_n ? "the place list has no map %s" : "no place list to pick a point of %s from", map);
            return 0;
        }
        snprintf(start, 64, "%s", q->point);
        snprintf(boot, 96, "%s", q->arrive);
        if (p->pos_set) spot_event(boot);
        return 1;
    }
    snprintf(start, 64, "%s", p->start);
    snprintf(boot, 96, "%s", p->boot);
    if (!strcmp(boot, "carrier")) {
        boot[0] = 0;
    } else if (!boot[0]) {
        const ListPoint *q = list_find(map, start);
        if (q) snprintf(boot, 96, "%s", q->arrive);   // "" when no entrance leads there: the carrier
        else snprintf(boot, 96, "%s", plain_arrival);
        if (p->pos_set) spot_event(boot);
        if (!q && list_n)
            snprintf(why, n, list_has_map(map) ? "the place list has no point %s in %s: asked with the plain arrival"
                                               : "the place list has no map %s: asked as given", list_has_map(map) ? start : map,
                     map);
    }
    return 1;
}

// ---- the arrival, the position, the camera

enum { S_IDLE, S_LOADING, S_PLACE, S_TURN, S_TURNED, S_CAMERA, S_CHECK, S_CHECK2 };
static struct {
    int state, tries, turns, saw_loading, arrived;
    uint64_t since, at, steady;
    const Plan *p;
    char map[64], start[64];
    int carrier, child_before;
    float target[3], yaw, first[3];
} W;
static volatile int32_t inject_stick[2], inject_zl;

// input.c poll_merged: what the warp holds on the pad (the hero turned towards the facing asked, the camera put
// behind him), after the script's input.
static int bench_holds_input(void);
void oot_warp_input(uint64_t *b, int32_t sl[2], int32_t sr[2]) {
    if (bench_holds_input()) {   // the tour's places measured alike: the player's buttons and sticks wait, Minus and
        const uint64_t menu = 1ull << B_MINUS | 1ull << B_PLUS;   // Plus held together (the menu) excepted
        *b = (*b & menu) == menu ? menu : 0;
        sl[0] = sl[1] = sr[0] = sr[1] = 0;
    }
    int32_t x = __atomic_load_n(&inject_stick[0], __ATOMIC_RELAXED), y = __atomic_load_n(&inject_stick[1], __ATOMIC_RELAXED);
    if (x || y) sl[0] = x, sl[1] = y;
    if (__atomic_load_n(&inject_zl, __ATOMIC_RELAXED)) *b |= 1ull << B_ZL;
}

static void stick_set(int32_t x, int32_t y) {
    __atomic_store_n(&inject_stick[0], x, __ATOMIC_RELAXED);
    __atomic_store_n(&inject_stick[1], y, __ATOMIC_RELAXED);
}

static uint64_t frame_now(void) { return __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED); }

static void time_text(char *out, size_t n) {
    int t = oot_day_seconds();
    if (t >= 0) snprintf(out, n, "%02d:%02d", t / 3600 % 24, t / 60 % 60);
    else snprintf(out, n, "time unknown");
}

// The map loaded after a request: said, and why when it is not the one asked.
static void arrival(Cpu *c, uint64_t base, uint64_t now) {
    char cur[64], reserved[64], when[32];
    game_text(c, base, HASH_CURRENT_MAP, cur, sizeof cur);
    game_text(c, base, HASH_RESERVED_MAP, reserved, sizeof reserved);
    int child = -1;
    game_flag(c, base, HASH_IS_CHILD, &child);
    time_text(when, sizeof when);
    float p[3] = {0}, yaw = 0;
    int hero = hero_pose(base, p, &yaw);
    rt_log("warp: frame %llu: arrived in %s (asked %s at %s) %.1f s after the request; the hero %s at %.2f %.2f %.2f "
           "facing %.0f; %s, %s", (unsigned long long)frame_now(), cur[0] ? cur : "?", W.map, W.start[0] ? W.start : "-",
           (now - W.at) / 1e9, hero ? "is" : "is not found", p[0], p[1], p[2], yaw,
           child < 0 ? "age unknown" : child ? "child" : "grown-up", when);
    if (cur[0] && strcmp(cur, W.map)) {
        char why[400];
        int at = snprintf(why, sizeof why, "the game loaded %s instead of %s", cur, W.map);
        const ListPoint *q = list_find(W.map, W.start);
        if (q && !q->entrances)
            at += snprintf(why + at, sizeof why - (size_t)at, "; no entrance of the game leads to %s, so its arrival "
                           "may depend on the story", W.start);
        int t = oot_day_seconds();
        if (t >= 0 && (t >= 18 * 3600 || t < 6 * 3600))
            at += snprintf(why + at, sizeof why - (size_t)at, "; it is night (%s): the game keeps the hero out of some "
                           "maps at night (REKARINA_DAYTIME=12:00 holds the day)", when);
        if (child >= 0 && child != W.child_before)
            at += snprintf(why + at, sizeof why - (size_t)at, "; the age changed with the map (%s before)",
                           W.child_before ? "child" : "grown-up");
        if (reserved[0] && strcmp(reserved, cur))
            at += snprintf(why + at, sizeof why - (size_t)at, "; the next map reserved is %s", reserved);
        rt_log("warp: LANDED ELSEWHERE: %s", why);
    }
}

static void put(Cpu *c, uint64_t base, const char *what) {
    int r = hero_put(c, base, W.target);
    if (r <= 0)
        rt_log("warp: the hero could not be put %s: %s", what, r < 0 ? "his controller is not of the class whose change "
               "of position is known" : "no hero or no controller");
}

// The stick that walks the hero towards the facing asked, from the camera's right; 0 without a camera.
static int stick_towards(uint64_t base, float yaw, int32_t *x, int32_t *y) {
    float rx, rz;
    if (!camera_right(base, &rx, &rz)) return 0;
    float dx = sinf(yaw / DEG), dz = cosf(yaw / DEG), fx = rz, fz = -rx;
    float right = dx * rx + dz * rz, front = dx * fx + dz * fz, len = hypotf(right, front);
    if (!(len > 0.01f)) return 0;
    *x = (int32_t)(right / len * 16000.0f), *y = (int32_t)(front / len * 16000.0f);   // half way: a walk, not a run
    return 1;
}

int oot_place_log_now(char *out, size_t n);

// DEBUG-WARPREPORT: REKARINA_WARP_REPORT=1 does once the hero stands where a warp put him what the menu's two buttons
// do (ui/menu.cpp: "Log where I am", then "Make a problem report", on a thread of its own as there), so a test run shows
// the lines both give.
static void report_thread(void *arg) {
    (void)arg;
    char path[1024];
    rt_log("warp: test report %s", report_make(path, sizeof path) ? path : "could not be made");
}

static void report_check(void) {
    char line[256];
    if (!cfg_get("REKARINA_WARP_REPORT")) return;
    if (!oot_place_log_now(line, sizeof line)) rt_log("warp: no place to log yet");
    if (!plat_thread_spawn(report_thread, NULL, "report", 256 * 1024)) rt_log("warp: the report's thread did not start");
}

// REKARINA_WARP_SHOTS=<count>:<step>[:<delay>]: count shots every step presents, from delay presents (default 30)
// after the hero stands where a warp put him, or after the arrival of a warp with no position; into REKARINA_SHOTS_DIR.
static void shots_arm(uint64_t f) {
    const char *e = cfg_get("REKARINA_WARP_SHOTS");
    unsigned long long count = 0, every = 1, delay = 30;
    if (!e || sscanf(e, "%llu:%llu:%llu", &count, &every, &delay) < 1 || !count) return;
    boot_shots_window(f + delay, count, every ? every : 1);
    rt_log("warp: shots from present %llu, %llu every %llu", f + delay, count, every ? every : 1);
}

static void in_place(Cpu *c, uint64_t base) {
    float p[3] = {0}, yaw = 0, cam = 0;
    int hero = hero_pose(base, p, &yaw), have_cam = camera_yaw(base, &cam);
    float off = hypotf(p[0] - W.target[0], p[2] - W.target[2]), dy = p[1] - W.target[1];
    float moved = sqrtf((p[0] - W.first[0]) * (p[0] - W.first[0]) + (p[1] - W.first[1]) * (p[1] - W.first[1]) +
                        (p[2] - W.first[2]) * (p[2] - W.first[2]));
    float turn = W.p->yaw_set ? remainderf(yaw - W.yaw, 360.0f) : 0;
    uint64_t f = frame_now();
    rt_log("warp: frame %llu: in place: the hero at %.2f %.2f %.2f facing %.0f (asked %.2f %.2f %.2f%s%.0f): %.2f m "
           "off, height %+.2f m, %s; camera facing %s%.0f", (unsigned long long)f, p[0], p[1], p[2], yaw, W.target[0],
           W.target[1], W.target[2], W.p->yaw_set ? " facing " : "", W.p->yaw_set ? W.yaw : 0.0f, off, dy,
           !hero ? "no hero" : moved < 0.15f ? "standing" : dy < -1.0f ? "FALLING" : "moving", have_cam ? "" : "unknown ",
           have_cam ? cam : 0.0f);
    if (hero && (off > 1.0f || dy < -1.0f || fabsf(turn) > 20.0f))
        rt_log("warp: the hero is NOT where asked (%.2f m off, height %+.2f m, facing %+.0f deg)", off, dy, turn);
    shots_arm(f);
    report_check();
}

static void place_tick(Cpu *c, uint64_t base, uint64_t now) {
    switch (W.state) {
    case S_LOADING: {
        int scene = perf_scene_frames_ago() <= 2, quiet = scene && !busy(base, c);
        float p[3], yaw;
        if (!scene) W.saw_loading = 1;
        if (W.saw_loading && quiet && hero_pose(base, p, &yaw)) {
            if (!W.steady) W.steady = now;
            if (now - W.steady < 1500000000ull) return;
            arrival(c, base, now);
            W.arrived = 1;
            if (!W.p->pos_set) shots_arm(frame_now());
            W.state = W.p->pos_set ? S_PLACE : S_IDLE, W.since = now;
            return;
        }
        W.steady = 0;
        if (now - W.at > 90000000000ull) {
            rt_log("warp: no arrival seen 90 s after the request (%s): %s", W.p->text,
                   W.saw_loading ? "an event still plays or the hero is not found" : "no loading screen came");
            W.state = S_IDLE, W.since = now;
        }
        return;
    }
    case S_PLACE: {
        float yaw;
        if (busy(base, c) || !hero_pose(base, W.first, &yaw)) {
            if (now - W.since > 30000000000ull) rt_log("warp: the hero was not found to put him"), W.state = S_IDLE;
            return;
        }
        put(c, base, "there");
        rt_log("warp: frame %llu: the hero is put at %.2f %.2f %.2f (from %.2f %.2f %.2f)", (unsigned long long)frame_now(),
               W.target[0], W.target[1], W.target[2], W.first[0], W.first[1], W.first[2]);
        W.state = S_TURN, W.since = now;
        return;
    }
    case S_TURN: {   // after a moment, the stick towards the facing asked, a quarter of a second
        if (now - W.since < 300000000ull) return;
        int32_t x = 0, y = 0;
        if (W.p->yaw_set && stick_towards(base, W.yaw, &x, &y)) stick_set(x, y);
        else if (W.p->yaw_set) rt_log("warp: no game camera found: the hero keeps his facing");
        W.state = S_TURNED, W.since = now;
        return;
    }
    case S_TURNED:   // the stick let go, then the hero put back where asked (the turn walked him a little)
        if (now - W.since >= 250000000ull) stick_set(0, 0);
        if (now - W.since < 600000000ull) return;
        if (W.p->yaw_set) {
            // a turn the game did not take (the hero still landing after the put, on stairs) is asked again
            float p[3], yaw;
            int off = hero_pose(base, p, &yaw) && fabsf(remainderf(yaw - W.yaw, 360.0f)) > 20.0f;
            put(c, base, "back");
            if (off && W.turns < 3) {
                W.turns++;
                rt_log("warp: the turn did not take (facing %.0f, asked %.0f): again, try %d", yaw, W.yaw, W.turns + 1);
                W.state = S_TURN, W.since = now;
                return;
            }
        }
        __atomic_store_n(&inject_zl, 1, __ATOMIC_RELAXED);   // the camera behind him (the target button)
        W.state = S_CAMERA, W.since = now;
        return;
    case S_CAMERA:
        if (now - W.since < 250000000ull) return;
        __atomic_store_n(&inject_zl, 0, __ATOMIC_RELAXED);
        W.state = S_CHECK, W.since = now;
        return;
    case S_CHECK: {   // a second later: falling (the ground not there yet in a map that streams it) puts him back
        float p[3], yaw;
        if (now - W.since < 1000000000ull) return;
        if (hero_pose(base, p, &yaw) && p[1] < W.target[1] - 2.0f && W.tries < 4) {
            W.tries++;
            rt_log("warp: the hero falls (%.2f m below): put back, try %d", W.target[1] - p[1], W.tries);
            put(c, base, "back");
            W.since = now;
            return;
        }
        if (hero_pose(base, p, &yaw)) memcpy(W.first, p, sizeof p);
        W.state = S_CHECK2, W.since = now;
        return;
    }
    case S_CHECK2:   // half a second later: still or not
        if (now - W.since < 500000000ull) return;
        in_place(c, base);
        W.state = S_IDLE, W.since = now;
        return;
    }
}

// ---- the hero's place in the log, the report and the menu

static PlatMutex place_lock = PLAT_MUTEX_INIT;
static char place_line[256];   // "<map>@x,y,z,yaw" and what goes with it, the latest seen
static char now_map[64];       // the map the hero was last seen in, his age (1 child, 0 grown-up, -1 unknown), when
static int now_child = -1;
static int now_life = -1, now_max_life = -1;   // the game's own numbers (-1 not read)
static uint64_t now_seen_ns;

// The map the hero is in and his age, for the Discord status (oot_place_names.c): 1 when he was seen in the last
// 5 s (a title screen or a long load has no hero, and the status then names no place).
// The game data manager (GAME_DATA_SLOT) for readers on other threads (oot_achievements.c): memory reads only, 0
// before the game made it.
uint64_t oot_game_data(void) {
    const RtLoaded *m = ldr_module(0);
    return m ? singleton(m->base, GAME_DATA_SLOT) : 0;
}

int oot_place_current(char *map, size_t n, int *child) {
    plat_mutex_lock(&place_lock);
    int ok = now_map[0] && now_seen_ns && plat_now_ns() - now_seen_ns < 5000000000ull;
    if (ok) snprintf(map, n, "%s", now_map), *child = now_child;
    plat_mutex_unlock(&place_lock);
    return ok;
}

// The hero's life and its most, as the game keeps them, seen with the place above: 1 when both were read.
int oot_hero_life(int *life, int *max_life) {
    plat_mutex_lock(&place_lock);
    int ok = now_seen_ns && plat_now_ns() - now_seen_ns < 5000000000ull && now_life >= 0 && now_max_life > 0;
    if (ok) *life = now_life, *max_life = now_max_life;
    plat_mutex_unlock(&place_lock);
    return ok;
}

// The light bar of a PlayStation pad following the hero (input.c pad_light_tick, gamepad thread, 50 times a second):
// 0 when his life is not known (no hero seen in the last 5 s: the title screen, a long load), else 1 with the colour in
// rgb. A fall of his life that leaves some flashes red for 150 ms, then at least 350 ms pass before the next flash; at
// one heart or less (4 quarters) the bar breathes orange once a second, from dim to full; otherwise it is SDL's colour
// for the first player, a dim blue. Colours and timings as in RenHDrum's reference integration that the Longshot
// project took over (read for behaviour). The life is HASH_LIFE of the game data, read by memory reads alone
// (oot_achievements.c oot_game_int_now), so the flash follows the hit within a poll and the game thread is not asked.
int oot_game_int_now(uint32_t hash, int *out);   // oot_achievements.c
int game_pad_light(uint64_t now_ns, uint8_t rgb[3]) {
    static int was = -1, said;
    static uint64_t hit_at;   // the latest flash's start, 0 none
    plat_mutex_lock(&place_lock);
    int seen = now_seen_ns && plat_now_ns() - now_seen_ns < 5000000000ull;
    plat_mutex_unlock(&place_lock);
    int life;
    if (!seen || !oot_game_int_now(HASH_LIFE, &life)) {
        was = -1;
        return 0;
    }
    if (!said++) rt_log("pad light: the light bar follows the hero's life (%d quarters of a heart now)", life);
    if (was >= 0 && life < was && life > 0 && (!hit_at || now_ns - hit_at >= 500000000ull)) hit_at = now_ns;
    was = life;
    if (hit_at && now_ns - hit_at < 150000000ull) {
        rgb[0] = 255, rgb[1] = 0, rgb[2] = 0;
    } else if (life <= 0 || life > 4) {
        rgb[0] = 0, rgb[1] = 0, rgb[2] = 64;
    } else {
        double t = (double)(now_ns % 1000000000ull) / 1e9, k = 0.15 + 0.85 * (1.0 - cos(6.283185307179586 * t)) / 2.0;
        rgb[0] = (uint8_t)lround(255.0 * k), rgb[1] = (uint8_t)lround(64.0 * k), rgb[2] = 0;
    }
    return 1;
}

// What a DualSense's R2 stands for (rumble_rh.c rh_extras, gamepad thread, by memory reads alone): 0 when both
// triggers are to be let go (no hero, a map loading, an event playing, the pause screen up), else 1 with RenHDrum's
// item kind of what the hero holds on ZR in *kind (0 nothing with a feel of its own, 1 the bow or the slingshot, 2 the
// two chain shooters, 3 the fire spell, 4 the hammer), its ammunition in *ammo (-1 nothing to count) and in *hits how
// many times his life has fallen with some left since a hero was first seen (L2's pulse). The item's code is a word
// of the hero's player object (his parts +0x358, then +0x7d0) and the pouch's counts are 32-bit integers of the game
// data: the codes, offsets and keys the Longshot project found for this build of the game (read for behaviour).
#define HERO_PLAYER 0x358
#define PLAYER_ZR_ITEM 0x7d0
#define HASH_ARROWS 0x518ec74bu   // the pouch's arrow count
#define HASH_SEEDS 0x5fadf7fcu    // the pouch's seed count
int oot_pause_shown(void);        // oot_menu_mouse.c
int oot_map_loading(void);        // below
int game_trigger_state(int *kind, int *ammo, int *hits) {
    static int life_was = -1, fell;
    const RtLoaded *m = ldr_module(0);
    uint64_t base = m ? m->base : 0, a = base ? hero_actor(base) : 0;
    int life;
    *hits = fell;
    if (!a || !oot_game_int_now(HASH_LIFE, &life)) {
        life_was = -1;   // no hero: a save loaded later with less life is no hit
        return 0;
    }
    if (life_was >= 0 && life < life_was && life > 0) fell++;
    life_was = life, *hits = fell;
    uint64_t events = singleton(base, EVENT_MGR_SLOT);
    if (!events || g64(events + EVENT_PLAYING) || oot_map_loading() == 1 || oot_pause_shown() == 1) return 0;
    uint64_t parts = g64(a + HERO_PARTS), player = parts ? g64(parts + HERO_PLAYER) : 0;
    uint32_t code = 0, pouch = 0;
    *kind = 0, *ammo = -1;
    if (!player || !plat_mem_read(player + PLAYER_ZR_ITEM, &code, 4)) return 1;
    switch (code) {
    case 0x04: *kind = 1, pouch = HASH_SEEDS; break;
    case 0x1e: case 0x2e: case 0x2f: case 0x30: *kind = 1, pouch = HASH_ARROWS; break;   // the bow, its three arrows
    case 0x05: case 0x06: *kind = 2; break;
    case 0x0a: *kind = 3; break;
    case 0x07: *kind = 4; break;
    }
    int n;
    if (pouch && oot_game_int_now(pouch, &n)) *ammo = n < 0 ? 0 : n;
    return 1;
}

int oot_place_text(char *out, size_t n) {
    plat_mutex_lock(&place_lock);
    int k = place_line[0] ? snprintf(out, n, "%s", place_line) : 0;
    plat_mutex_unlock(&place_lock);
    return k > 0;
}

// The menu's button (ui/menu.cpp): the latest place into the log; 1 there was one.
int oot_place_log_now(char *out, size_t n) {
    if (!oot_place_text(out, n)) return 0;
    rt_log("place: asked from the menu: %s", out);
    return 1;
}

// Whether the game loads a map now ("Sequence_IsLoadingBanc", read by oot_warp_tick): 1 it does, 0 it does not, -1
// not known (no hero was seen yet, the flag is not there, or the last look is over a second old: the game thread
// stands). vk_texture.c vk_texture_map_leaving tells a map change from a pause screen by it.
static int map_loading = -1;
static uint64_t map_loading_ns;
int oot_map_loading(void) {
    uint64_t at = __atomic_load_n(&map_loading_ns, __ATOMIC_RELAXED);
    return at && plat_now_ns() - at < 1000000000ull ? __atomic_load_n(&map_loading, __ATOMIC_RELAXED) : -1;
}

// The first grown-up night's time lock (found by the Longshot project): the clock update (main+0x3cdfc8) asks
// main+0x345c020 whether to hold the clock, and it holds it while a story quest is not done and the saved bool 0x8592aa82
// is 1. The game sets that bool when the hero grows up and clears it only on the arrival from the Market's main gate onto
// the field, so a save that reaches the field another way (a warp song, a save made there with it set) stays at night
// for good: the songs and the time of day change the clock for a moment, then it goes back. The lock belongs to the
// Market's maps (the temple is inside them) and the sages' room: anywhere else the bool is cleared through the game's own
// bool setter, which queues the save's copy too (a write of the live byte alone comes back at the next load). Never while
// an event plays or a map loads (the field's arrival clears it itself); in those two maps only for a child, a state the
// game does not leave. REKARINA_FIRST_NIGHT_FIX=0 leaves it for a run.
#define HASH_FIRST_NIGHT 0x8592aa82u
static void first_night_fix(Cpu *c, uint64_t base, const char *map, int child, uint64_t now) {
    static int on = -1;
    static uint64_t quiet_until;
    static const char *keep[2];
    if (on < 0) {
        const char *e = cfg_get("REKARINA_FIRST_NIGHT_FIX");
        on = !(e && (e[0] == '0' || e[0] == 'n' || e[0] == 'N' || e[0] == 'f' || e[0] == 'F'));
        keep[0] = letters_back("Znexrg"), keep[1] = letters_back("FntrEbbz");
    }
    int set = 0;
    if (!on || !map[0] || now < quiet_until || !game_flag(c, base, HASH_FIRST_NIGHT, &set) || !set) return;
    if ((!strncmp(map, keep[0], strlen(keep[0])) || !strncmp(map, keep[1], strlen(keep[1]))) && child != 1) return;
    if (busy(base, c)) return;
    uint64_t mgr = singleton(base, GAME_DATA_SLOT);
    if (!mgr) return;
    Cpu saved = *c;
    c->sp = (c->sp - 0x40) & ~0xfull;
    rt_call(c, base + FN_GAME_DATA_SET_BOOL, 3, mgr, 0, (uint64_t)HASH_FIRST_NIGHT);
    *c = saved;
    quiet_until = now + 5000000000ull;   // the game applies its queue at its next update: one write, then a look later
    rt_log("place: cleared the first grown-up night's time lock (the save was in %s, %s, away from the maps that keep "
           "it); REKARINA_FIRST_NIGHT_FIX=0 leaves it", map, child < 0 ? "age unknown" : child ? "child" : "grown-up");
}

static void place_watch(Cpu *c, uint64_t base, uint64_t now) {
    static uint64_t next_read, next_log, steady;
    static char said_map[64];
    if (now < next_read) return;
    next_read = now + 500000000ull;
    char map[64], when[32];
    float p[3], yaw, cam = 0;
    // the hero first: memory reads only, and with a hero the game data the calls below ask is there (play, not boot)
    if (!hero_pose(base, p, &yaw) || !game_text(c, base, HASH_CURRENT_MAP, map, sizeof map) || !map[0]) return;
    int child = -1, have_cam = camera_yaw(base, &cam), quiet = perf_scene_frames_ago() <= 2 && !busy(base, c);
    game_flag(c, base, HASH_IS_CHILD, &child);
    first_night_fix(c, base, map, child, now);
    int life = -1, max_life = -1;
    if (!game_int(c, base, HASH_LIFE, &life)) life = -1;
    if (!game_int(c, base, HASH_MAX_LIFE, &max_life)) max_life = -1;
    {   // the raw numbers into the log the first time and when the most changes: their unit shows there
        static int said_max = -2;
        if (max_life != said_max) {
            said_max = max_life;
            rt_log("place: the hero's life reads %d of %d (game data)", life, max_life);
        }
    }
    time_text(when, sizeof when);
    plat_mutex_lock(&place_lock);
    snprintf(now_map, sizeof now_map, "%s", map), now_child = child, now_seen_ns = now;
    now_life = life, now_max_life = max_life;
    plat_mutex_unlock(&place_lock);
    char line[256];
    snprintf(line, sizeof line, "%s@%.2f,%.2f,%.2f,%.0f (%s, %s, camera %s%.0f)", map, p[0], p[1], p[2], yaw,
             child < 0 ? "age unknown" : child ? "child" : "grown-up", when, have_cam ? "" : "unknown ", have_cam ? cam : 0);
    if (quiet) {
        plat_mutex_lock(&place_lock);
        snprintf(place_line, sizeof place_line, "%s", line);
        plat_mutex_unlock(&place_lock);
    }
    int arrived = strcmp(map, said_map) != 0;
    steady = quiet ? (steady ? steady : now) : 0;
    if (arrived ? !(steady && now - steady >= 2000000000ull) : now < next_log) return;
    if (arrived) snprintf(said_map, sizeof said_map, "%s", map);
    static uint64_t period;   // REKARINA_PLACE_LOG_S=<seconds> (a test knob): the place every so often, default 60
    if (!period) {
        const char *e = cfg_get("REKARINA_PLACE_LOG_S");
        period = (uint64_t)((e && atof(e) >= 0.5 ? atof(e) : 60.0) * 1e9);
    }
    next_log = now + period;
    rt_log("place: %s %s at %.2f %.2f %.2f facing %.0f, camera facing %s%.0f, %s, %s; for a test run: "
           "REKARINA_WARP_AT=<seconds>:%s@%.2f,%.2f,%.2f,%.0f", arrived ? "arrived in" : "in", map, p[0], p[1], p[2], yaw,
           have_cam ? "" : "unknown ", have_cam ? cam : 0, child < 0 ? "age unknown" : child ? "child" : "grown-up", when,
           map, p[0], p[1], p[2], yaw);
}

// ---- the pad read

// ---- the benchmark (the launcher's Benchmark button)
//
// REKARINA_BENCHMARK=<file>: once the hero is in play (the launcher also asks for the title's skip and noon), the warp
// plan is a tour of four places, the field, the Market, the forest and the village, each in the hero's own age. At
// each the hero stands still where he arrives: 5 s to settle, then 20 s of frames counted as the frame-time summary
// counts them (perf.c perf_bench_begin). The game's saves are held meanwhile (fs_host.c fs_save_hold), so a tour leaves
// none behind even outside the launcher's copy of the profile. Then <file> gets one line per place and the whole, the
// log the same lines, and the game closes as by its window's button. A place the game would not go to is named so.
enum { BENCH_PLACES = 4, B_WAIT_PLAY = 0, B_IDLE, B_LOADING, B_SETTLE, B_WINDOW, B_RESULT, B_DONE };
#define BENCH_SETTLE_NS 5000000000ull
#define BENCH_WINDOW_NS 20000000000ull
static struct {
    int state, cur;
    uint64_t since, play_since, t_start;
    struct { int tried, ok, child; char map[64]; PerfBench r; } at[BENCH_PLACES];
} B;

// REKARINA_BENCHMARK as the game started with it, NULL without one. Asked by the title's skip (romfs.c), the day's
// clock (oot_fps.c) and the tour; taken at the first ask, so the value stays after bench_wanted took the line out of
// rekarina.ini.
const char *oot_bench_value(void) {
    static char value[PLAT_PATH_MAX * 3 + 48];
    static int state;   // 0 not taken, 1 taken (none), 2 taken
    static PlatMutex lock = PLAT_MUTEX_INIT;
    int s = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    if (!s) {
        plat_mutex_lock(&lock);
        if (!(s = state)) {
            const char *e = cfg_get("REKARINA_BENCHMARK");
            s = e && *e ? 2 : 1;
            if (s == 2) snprintf(value, sizeof value, "%s", e);
            __atomic_store_n(&state, s, __ATOMIC_RELEASE);
        }
        plat_mutex_unlock(&lock);
    }
    return s == 2 ? value : NULL;
}

// A benchmark line in rekarina.ini (the menu's "Run the benchmark" writes it and restarts into the tour) runs once: it
// goes from the file as the tour begins, so closing the game during the tour cancels it (a player's next start ran the
// tour again, 2.0.10-rc.23), and the end starts the game again for play. A .bat's variable stays its own and the game
// closes at the end, as it does where the file is not written (REKARINA_INI_READONLY of test runs): a restart would run
// the tour again.
static int bench_on;        // the tour runs in this process (bench_wanted said so): the menu's row stops it
static int bench_from_ini;  // its line was taken out of rekarina.ini: the end (or a stop) restarts for play
static int bench_wanted(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = oot_bench_value();
        on = e != NULL;
        if (on) {
            __atomic_store_n(&bench_on, 1, __ATOMIC_RELAXED);
            fs_save_hold = 1;
            static const char *const key[] = {"BENCHMARK"};
            int ro = cfg_from_env("REKARINA_INI_READONLY") && cfg_bool("REKARINA_INI_READONLY");
            if (!cfg_from_env("REKARINA_BENCHMARK") && !ro && cfg_reset(key, 1) && cfg_save())
                __atomic_store_n(&bench_from_ini, 1, __ATOMIC_RELAXED);
            int bench_word_on(const char *v);   // below
            rt_log("benchmark: a tour of %d places (%s), results into %s; the game's saves are held until it ends%s",
                   BENCH_PLACES, BENCH_PLAN, bench_word_on(e) ? RT_FILE_STEM "-benchmark.txt beside the log" : e,
                   bench_from_ini ? "; its line left rekarina.ini (it runs once)" : "");
        }
    }
    return on;
}

// REKARINA_BENCHMARK=1 (or on, true, yes): the results go to logs/rekarina-benchmark.txt beside the log, so a line in
// rekarina.ini or a .bat needs no path; any other value is the file's own path.
int bench_word_on(const char *v) {
    static const char *const words[] = {"1", "on", "true", "yes"};
    for (size_t i = 0; v && i < sizeof words / sizeof *words; i++) {
        size_t k = 0;
        while (words[i][k] && v[k] && (v[k] | 0x20) == words[i][k]) k++;
        if (!words[i][k] && !v[k]) return 1;
    }
    return 0;
}

static void bench_write(void) {
    const char *path = oot_bench_value();
    char auto_path[PLAT_PATH_MAX * 3 + 48];
    if (bench_word_on(path)) {
        const char *lp = rt_log_path();
        snprintf(auto_path, sizeof auto_path, "%s", lp ? lp : "");
        char *cut = lp ? plat_last_sep(auto_path) : NULL, *f = lp ? strrchr(auto_path, '/') : NULL;
        if (f > cut) cut = f;
        if (cut) snprintf(cut + 1, sizeof auto_path - (size_t)(cut + 1 - auto_path), RT_FILE_STEM "-benchmark.txt");
        else snprintf(auto_path, sizeof auto_path, RT_FILE_STEM "-benchmark.txt");
        path = auto_path;
    }
    double secs = 0, frames = 0, sum_ms = 0, low1 = 0, low01 = 0;
    int n = 0;
    char lines[BENCH_PLACES + 1][320];
    for (int i = 0; i < BENCH_PLACES; i++) {
        const char *name = plan_n > i ? plan[i].text : "?";
        if (!strcmp(name, "forest2")) name = "forest";
        if (!B.at[i].ok) {
            snprintf(lines[i], sizeof lines[i], "place %s: not measured (%s)", name,
                     B.at[i].tried ? "the game did not arrive there" : "the game would not go there");
            continue;
        }
        const PerfBench *r = &B.at[i].r;
        snprintf(lines[i], sizeof lines[i], "place %s: %s, %s; %.1f s, %llu frames, mean %.1f fps, 1%% low %.1f fps, "
                 "0.1%% low %.1f fps, over 25 ms %llu, over 50 ms %llu", name, B.at[i].map[0] ? B.at[i].map : "?",
                 B.at[i].child ? "child" : "grown-up", r->secs, (unsigned long long)r->frames, r->mean_fps, r->low1_fps,
                 r->low01_fps, (unsigned long long)r->over25, (unsigned long long)r->over50);
        n++, secs += r->secs, frames += (double)r->frames;
        if (r->mean_fps > 0) sum_ms += r->frames * 1000.0 / r->mean_fps;
        low1 += r->low1_fps, low01 += r->low01_fps;
    }
    // the whole: frames over time across the places; the lows as the places' average (each window's own percentile)
    if (n) snprintf(lines[BENCH_PLACES], sizeof lines[BENCH_PLACES], "all: %d of %d places, %.1f s, mean %.1f fps, "
                    "1%% low %.1f fps, 0.1%% low %.1f fps (the places' average)", n, BENCH_PLACES, secs,
                    sum_ms > 0 ? frames * 1000.0 / sum_ms : 0.0, low1 / n, low01 / n);
    else snprintf(lines[BENCH_PLACES], sizeof lines[BENCH_PLACES], "all: no place measured");
    for (int i = 0; i <= BENCH_PLACES; i++) rt_log("benchmark: %s", lines[i]);
    FILE *f = path ? fopen(path, "w") : NULL;
    if (!f) {
        rt_log("benchmark: could not write %s", path ? path : "(no file)");
        return;
    }
    fprintf(f, "rekarina-benchmark 1\nbuild %s\ntook %.0f s\n", rt_port_version, (plat_now_ns() - B.t_start) / 1e9);
    for (int i = 0; i <= BENCH_PLACES; i++) fprintf(f, "%s\n", lines[i]);
    char *info = malloc(16384);
    if (info && sysinfo_text(info, 16384) > 0) fprintf(f, "\n%s", info);   // OS, CPU, RAM, GPU, settings in effect
    free(info);
    fclose(f);
}

// 1 while a benchmark tour runs in this process (ui/menu.cpp: its row stops it)
int oot_bench_running(void) { return __atomic_load_n(&bench_on, __ATOMIC_RELAXED) && B.state != B_DONE; }

// The menu's "Stop the benchmark" (any thread): the tour's next tick ends it without results (bench_tick).
static int bench_stop_asked;
void oot_bench_stop(void) {
    if (oot_bench_running()) __atomic_store_n(&bench_stop_asked, 1, __ATOMIC_RELAXED);
}

// 1 from the tour's start in play to its end: the player's input is held back (oot_warp_input), so a run measures the
// spots as the tour leaves them (a player moved the hero in one, 2.0.10-rc.23)
static int bench_holds_input(void) {
    int s = B.state;
    return __atomic_load_n(&bench_on, __ATOMIC_RELAXED) && s != B_WAIT_PLAY && s != B_DONE;
}
int oot_bench_holds_input(void) { return bench_holds_input(); }   // input.c: the mouse's direct camera path

// 1 while the tour holds the warp plan (not in play yet, or a place being measured)
static int bench_tick(Cpu *c, uint64_t base, uint64_t now) {
    if (B.state != B_DONE && __atomic_load_n(&bench_stop_asked, __ATOMIC_RELAXED)) {
        // stopped from the menu: no results, and the game starts again for play (the line already left rekarina.ini)
        // or closes (a .bat's variable, which would run the tour again at a restart); the saves stay held to the end
        if (B.state == B_WINDOW) perf_bench_end();
        B.state = B_DONE;
        int again = __atomic_load_n(&bench_from_ini, __ATOMIC_RELAXED);
        rt_log("benchmark: stopped from the menu: no results; the game %s", again ? "starts again for play" : "closes");
        if (again) gfx_window_request_restart();
        else gfx_window_request_close();
        return 1;
    }
    switch (B.state) {
    case B_WAIT_PLAY: {   // in play for 3 s: the hero seen, no map loading, no event
        int in_play = now_seen_ns && now - now_seen_ns < 1000000000ull && !busy(base, c);
        if (!in_play) {
            B.play_since = 0;
            return 1;
        }
        if (!B.play_since) B.play_since = now;
        if (now - B.play_since < 3000000000ull) return 1;
        B.t_start = now;
        rt_log("benchmark: frame %llu: in play, the tour starts", (unsigned long long)frame_now());
        B.state = B_IDLE;
        return 0;
    }
    case B_LOADING:   // the warp's arrival came (place_tick S_LOADING), or 90 s passed without one
        if (!W.arrived) {
            rt_log("benchmark: %s: no arrival, not measured", plan[B.cur].text);
            B.state = B_IDLE;
            return 0;
        }
        B.state = B_SETTLE, B.since = now;
        return 1;
    case B_SETTLE:
        if (now - B.since < BENCH_SETTLE_NS) return 1;
        game_text(c, base, HASH_CURRENT_MAP, B.at[B.cur].map, sizeof B.at[B.cur].map);
        B.at[B.cur].child = 1;
        game_flag(c, base, HASH_IS_CHILD, &B.at[B.cur].child);
        perf_bench_begin();
        rt_log("benchmark: frame %llu: %s: counting %.0f s", (unsigned long long)frame_now(), plan[B.cur].text,
               BENCH_WINDOW_NS / 1e9);
        B.state = B_WINDOW, B.since = now;
        return 1;
    case B_WINDOW:
        if (now - B.since < BENCH_WINDOW_NS) return 1;
        perf_bench_end();
        B.state = B_RESULT, B.since = now;
        return 1;
    case B_RESULT:
        if (perf_bench_result(&B.at[B.cur].r)) {
            B.at[B.cur].ok = 1;
            B.state = B_IDLE;
            return 0;
        }
        if (now - B.since > 5000000000ull) {   // no frame shown in 5 s to close the window
            rt_log("benchmark: %s: the window did not close: not measured", plan[B.cur].text);
            B.state = B_IDLE;
            return 0;
        }
        return 1;
    case B_IDLE:
        if (plan_next < plan_n) return 0;
        bench_write();   // (the saves stay held to the end: a commit at exit would keep the tour's place)
        B.state = B_DONE;
        if (__atomic_load_n(&bench_from_ini, __ATOMIC_RELAXED)) {   // its line left rekarina.ini (bench_wanted)
            rt_log("benchmark: done: the game starts again for play");
            gfx_window_request_restart();
            return 1;
        }
        rt_log("benchmark: done: the game closes");
        gfx_window_request_close();
        return 1;
    default:
        return 1;
    }
}

void oot_warp_tick(Cpu *c) {
    static uint64_t retry_at, tries, gap_until;
    const RtLoaded *m = ldr_module(0);
    if (!m) return;
    uint64_t base = m->base, now = plat_now_ns();
    static uint64_t t0;
    if (!t0) t0 = now;
    void oot_sunfit_probe(uint64_t base);   // DEBUG-SUNFIT (oot_sunfit.c)
    oot_sunfit_probe(base);
    void oot_title_skip_tick(Cpu *c, uint64_t base);   // Skip title screen: the save list's pick (oot_title_skip.c)
    oot_title_skip_tick(c, base);
    if (plan_n < 0) plan_parse();
    place_watch(c, base, now);
    if (now_seen_ns) {   // (once a hero was seen: the game data is there) whether the game loads a map now, ten looks a second
        static uint64_t next_load_look;
        if (now >= next_load_look) {
            next_load_look = now + 100000000ull;
            int loading = 0, known = game_flag(c, base, HASH_IS_LOADING, &loading);
            __atomic_store_n(&map_loading, known ? loading : -1, __ATOMIC_RELAXED);
            __atomic_store_n(&map_loading_ns, now, __ATOMIC_RELAXED);
        }
    }
    if (W.state != S_IDLE) {
        static uint64_t next_look;   // the state's checks read the game a few dozen times: twenty times a second is enough
        if (now < next_look) return;
        next_look = now + 50000000ull;
        place_tick(c, base, now);
        if (W.state == S_IDLE) gap_until = now + 8000000000ull;   // the game needs a few seconds between two changes
        return;
    }
    if (bench_wanted() && bench_tick(c, base, now)) return;
    if (plan_next >= plan_n || (double)(now - t0) / 1e9 < plan[plan_next].at || now < retry_at || now < gap_until) return;
    const Plan *p = &plan[plan_next];
    if (p->list) {
        list_log();
        plan_next++;
        return;
    }
    memset(&W, 0, sizeof W);
    W.p = p, W.at = now, W.since = now;
    if (p->pos_set) memcpy(W.target, p->pos, sizeof W.target), W.yaw = p->yaw;
    if (!p->named && !p->map[0]) {   // a position in the map the hero is in
        rt_log("warp: frame %llu: %s: the hero is put there in this map", (unsigned long long)frame_now(), p->text);
        W.state = S_PLACE;
        plan_next++;
        return;
    }
    int child = 1;
    game_flag(c, base, HASH_IS_CHILD, &child);
    char why[200];
    char boot[96];
    int r = plan_resolve(p, child, W.map, W.start, boot, why, sizeof why) ? 1 : -1;
    if (why[0]) rt_log("warp: %s: %s", p->text, why);
    W.child_before = child, W.carrier = r > 0 && !boot[0];
    if (r > 0) r = warp(c, base, p->text, W.map, W.start, W.carrier ? NULL : boot);
    if (r == 0 && ++tries < 120) {   // not ready: again in a second, for two minutes
        retry_at = now + 1000000000ull;
        return;
    }
    if (r <= 0) {
        rt_log("warp: %s given up", p->text);
        gap_until = now + 1000000000ull;
    } else {
        __atomic_add_fetch(&warps_made, 1, __ATOMIC_RELAXED);
        W.state = S_LOADING;
        if (bench_wanted() && plan_next < BENCH_PLACES) B.state = B_LOADING, B.cur = plan_next, B.at[plan_next].tried = 1;
        if (p->pos_set) {
            const ListPoint *q = list_find(W.map, W.start);
            if (q)
                rt_log("warp: then the hero is put %.0f m from the arrival point %s", sqrtf((q->x - p->pos[0]) *
                       (q->x - p->pos[0]) + (q->z - p->pos[2]) * (q->z - p->pos[2])), W.start[0] ? W.start : "-");
        }
    }
    plan_next++, tries = 0;
}

// The map changes a warp asked for so far (input.c: the "+" script lines count from the arrival after the latest).
int oot_warps_made(void) { return __atomic_load_n(&warps_made, __ATOMIC_RELAXED); }
#endif
