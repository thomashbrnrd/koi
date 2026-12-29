// mii:e / mii:u: the Mii database. Empty (no Miis made on this console); BuildDefault / BuildRandom answer with a
// CharInfo (0x58 bytes) that passes nn::mii's CharInfo verification - every field in its range, a create id with the
// RFC 4122 variant bits, a nickname. An out-of-range field makes the game's Mii engine drop the character without a
// word: Mario Kart 8 Deluxe then reads through the model it never made (a null this + 0x48b4).
#include "../ipc64.h"

// CharInfo field offsets (switchbrew / Ryujinx CharInfo)
enum {
    CI_CREATE_ID = 0x00, CI_NICKNAME = 0x10, CI_FONT_REGION = 0x26, CI_FAVORITE_COLOR, CI_GENDER, CI_HEIGHT, CI_BUILD,
    CI_TYPE, CI_REGION_MOVE, CI_FACELINE_TYPE, CI_FACELINE_COLOR, CI_FACELINE_WRINKLE, CI_FACELINE_MAKE, CI_HAIR_TYPE,
    CI_HAIR_COLOR, CI_HAIR_FLIP, CI_EYE_TYPE, CI_EYE_COLOR, CI_EYE_SCALE, CI_EYE_ASPECT, CI_EYE_ROTATE, CI_EYE_X,
    CI_EYE_Y, CI_EYEBROW_TYPE, CI_EYEBROW_COLOR, CI_EYEBROW_SCALE, CI_EYEBROW_ASPECT, CI_EYEBROW_ROTATE, CI_EYEBROW_X,
    CI_EYEBROW_Y, CI_NOSE_TYPE, CI_NOSE_SCALE, CI_NOSE_Y, CI_MOUTH_TYPE, CI_MOUTH_COLOR, CI_MOUTH_SCALE,
    CI_MOUTH_ASPECT, CI_MOUTH_Y, CI_BEARD_COLOR, CI_BEARD_TYPE, CI_MUSTACHE_TYPE, CI_MUSTACHE_SCALE, CI_MUSTACHE_Y,
    CI_GLASS_TYPE, CI_GLASS_COLOR, CI_GLASS_SCALE, CI_GLASS_Y, CI_MOLE_TYPE, CI_MOLE_SCALE, CI_MOLE_X, CI_MOLE_Y,
    CI_SIZE = 0x58
};

enum { SOURCE_FLAG_DEFAULT = 2, N_DEFAULT = 6 };

// a default Mii (the console's BuildDefault <index>, 0-2 male, 3-5 female; the console's differ by their shirt only): colors already as common colors (ver3
// hair 1 -> 1, eye 0 -> 8, mouth 0 -> 19, glass 0 -> 8, beard 0 -> 8)
static void char_info_default(uint8_t *p, uint32_t seed) {
    memset(p, 0, CI_SIZE);
    for (int i = 0; i < 16; i++) p[CI_CREATE_ID + i] = (uint8_t)(0x5a + i * 29 + seed * 131 + (seed >> 8));
    p[CI_CREATE_ID + 6] = (uint8_t)((p[CI_CREATE_ID + 6] & 0x0f) | 0x40);  // version 4
    p[CI_CREATE_ID + 8] = (uint8_t)((p[CI_CREATE_ID + 8] & 0x3f) | 0x80);  // variant: what IsValid checks
    static const char name[] = "no name";
    for (int i = 0; name[i]; i++) p[CI_NICKNAME + i * 2] = (uint8_t)name[i];
    static const uint8_t face[] = {
        [CI_HEIGHT] = 64, [CI_BUILD] = 64, [CI_HAIR_TYPE] = 33, [CI_HAIR_COLOR] = 1, [CI_EYE_TYPE] = 2,
        [CI_EYE_COLOR] = 8, [CI_EYE_SCALE] = 4, [CI_EYE_ASPECT] = 3, [CI_EYE_ROTATE] = 4, [CI_EYE_X] = 2,
        [CI_EYE_Y] = 12, [CI_EYEBROW_TYPE] = 6, [CI_EYEBROW_COLOR] = 1, [CI_EYEBROW_SCALE] = 4,
        [CI_EYEBROW_ASPECT] = 3, [CI_EYEBROW_ROTATE] = 6, [CI_EYEBROW_X] = 2, [CI_EYEBROW_Y] = 10,
        [CI_NOSE_TYPE] = 1, [CI_NOSE_SCALE] = 4, [CI_NOSE_Y] = 9, [CI_MOUTH_TYPE] = 23, [CI_MOUTH_COLOR] = 19,
        [CI_MOUTH_SCALE] = 4, [CI_MOUTH_ASPECT] = 3, [CI_MOUTH_Y] = 13, [CI_BEARD_COLOR] = 8,
        [CI_MUSTACHE_SCALE] = 4, [CI_MUSTACHE_Y] = 10, [CI_GLASS_COLOR] = 8, [CI_GLASS_SCALE] = 4,
        [CI_GLASS_Y] = 10, [CI_MOLE_SCALE] = 4, [CI_MOLE_X] = 2, [CI_MOLE_Y] = 20,
    };
    for (unsigned i = CI_FONT_REGION; i < sizeof face; i++) p[i] = face[i];
    if (seed < N_DEFAULT) {
        static const uint8_t color[N_DEFAULT] = {0, 4, 10, 1, 7, 9};
        p[CI_FAVORITE_COLOR] = color[seed];
        if (seed >= 3) p[CI_GENDER] = 1;
        static const uint8_t parts[] = {CI_HAIR_TYPE, CI_HAIR_COLOR, CI_FACELINE_COLOR, CI_FACELINE_TYPE, CI_EYE_TYPE, CI_EYEBROW_TYPE, CI_MOUTH_TYPE};
        static const uint8_t look[N_DEFAULT][sizeof parts] = {{33, 1, 0, 0, 2, 6, 23},  {37, 3, 1, 1, 8, 6, 23}, {43, 0, 4, 2, 2, 6, 26},
                                                              {12, 1, 0, 0, 2, 6, 23},  {13, 0, 2, 1, 2, 6, 26}, {20, 6, 0, 2, 8, 6, 23}};
        for (unsigned i = 0; i < sizeof parts; i++) p[parts[i]] = look[seed][i];
    }
}

// BuildRandom(age, gender, race): the default face with the parts a crowd tells apart picked from their ranges
static void char_info_random(uint8_t *p, int gender, uint32_t seed) {
    char_info_default(p, seed);
    uint32_t x = seed * 2654435761u + 0x9e3779b9u;
#define PICK(n) (x = x * 1103515245u + 12345u, (uint8_t)((x >> 16) % (n)))
    p[CI_GENDER] = gender == 0 || gender == 1 ? (uint8_t)gender : PICK(2);
    p[CI_FAVORITE_COLOR] = PICK(12);
    p[CI_HEIGHT] = PICK(128);
    p[CI_BUILD] = PICK(128);
    p[CI_FACELINE_TYPE] = PICK(12);
    p[CI_FACELINE_COLOR] = PICK(6);
    p[CI_HAIR_TYPE] = PICK(132);
    p[CI_HAIR_COLOR] = (uint8_t)(1 + PICK(7));
    p[CI_HAIR_FLIP] = PICK(2);
    p[CI_EYE_TYPE] = PICK(60);
    p[CI_EYE_COLOR] = (uint8_t)(8 + PICK(6));
    p[CI_EYEBROW_TYPE] = PICK(24);
    p[CI_EYEBROW_COLOR] = p[CI_HAIR_COLOR];
    p[CI_NOSE_TYPE] = PICK(18);
    p[CI_MOUTH_TYPE] = PICK(36);
    p[CI_MOUTH_COLOR] = (uint8_t)(19 + PICK(5));
#undef PICK
}

static void database(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    static uint32_t built;
    switch (req->cmd) {
    case 0: case 1: OUT(uint8_t, 0) = 0; resp_size(resp, 4); break;  // IsUpdated / IsFullDatabase
    case 2:  // GetCount(SourceFlag): the database is empty, the defaults are always there
        OUT(int32_t, 0) = IN(uint32_t, 0) & SOURCE_FLAG_DEFAULT ? N_DEFAULT : 0;
        resp_size(resp, 4);
        break;
    case 3: case 4: {  // Get(SourceFlag) -> CharInfoElement[] (CharInfo + u32 source) / Get1 -> CharInfo[]
        // what a game falls back on when the player has no Mii (Mario Kart 8 Deluxe builds its racer from these)
        IpcBuf *b = out_buf(req, 0);
        uint32_t stride = req->cmd == 3 ? CI_SIZE + 4 : CI_SIZE, n = 0;
        if (b && (IN(uint32_t, 0) & SOURCE_FLAG_DEFAULT))
            for (; n < N_DEFAULT && (n + 1) * stride <= b->size; n++) {
                uint8_t *p = (uint8_t *)G2H(b->addr) + n * stride;
                char_info_default(p, n);
                if (stride > CI_SIZE) *(uint32_t *)(p + CI_SIZE) = 1;  // Source::Default
            }
        OUT(int32_t, 0) = (int32_t)n;
        resp_size(resp, 4);
        break;
    }
    case 9: case 10: OUT(int32_t, 0) = 0; resp_size(resp, 4); break;  // Get2 / Get3 (StoreData): none
    case 5:  // UpdateLatest(CharInfo, SourceFlag) -> CharInfo: the database's newer copy of a Mii - none here
        // (nothing is in the database, a default Mii never is: NotFound, as the console answers, and the caller keeps
        // its own copy - Mario Kart 8 Deluxe with its saved Mii; zeroes as the answer built its racer from nothing)
        memcpy(resp->data, req->data, CI_SIZE);
        resp_size(resp, CI_SIZE);
        resp->result = MAKE_RESULT(126, 4);
        break;
    case 6:  // BuildRandom(age, gender, race) -> CharInfo
        char_info_random(resp->data, IN(int32_t, 4), built++);
        resp_size(resp, CI_SIZE);
        break;
    case 7:  // BuildDefault(index) -> CharInfo
        char_info_default(resp->data, (uint32_t)IN(int32_t, 0));
        resp_size(resp, CI_SIZE);
        break;
    case 21: OUT(int32_t, 0) = -1; resp_size(resp, 4); break;  // GetIndex: not found
    default: ipc_report_unhandled(s, req);
    }
}
static void mii_root(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("IDatabaseService", database, NULL));
}
SERVICE("mii:e", mii_e) { mii_root(s, req, resp); }
SERVICE("mii:u", mii_u) { mii_root(s, req, resp); }
