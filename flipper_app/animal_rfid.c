/*
 * Animal RFID - Flipper Zero external app (.fap)
 *
 * 1. Lit une puce animale FDX-B (ISO 11784/11785, 134,2 kHz) via LFRFIDWorker.
 * 2. Affiche le numero a 15 chiffres (LED verte + vibration courte).
 * 3. Emule un tag NFC Type 2 (NTAG215) contenant un enregistrement NDEF URI
 *    qui ouvre la page relais GitHub Pages sur le telephone.
 */

/* ============================================================================
 * CONFIGURATION : A MODIFIER AVANT COMPILATION
 * URL de votre page GitHub Pages (avec le "/" final).
 * Exemple : "https://monpseudo.github.io/animal-rfid/"
 * ==========================================================================*/
#define RELAY_BASE_URL "https://ahkzds.github.io/animal-rfid/"

#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/variable_item_list.h>
#include <gui/modules/widget.h>
#include <notification/notification_messages.h>
#include <storage/storage.h>
#include <dialogs/dialogs.h>
#include <toolbox/path.h>

#include <lfrfid/lfrfid_worker.h>
#include <lfrfid/lfrfid_dict_file.h>
#include <lfrfid/protocols/lfrfid_protocols.h>
#include <toolbox/protocols/protocol_dict.h>

#include <nfc/nfc.h>
#include <nfc/nfc_device.h>
#include <nfc/nfc_listener.h>

#include <stdio.h>
#include <string.h>

#define TAG "AnimalRFID"

#define NFC_TAG_PATH APP_DATA_PATH("relay_tag.nfc")

/* Dossier des signaux enregistres par l'app 125 kHz RFID native */
#define LFRFID_FOLDER   EXT_PATH("lfrfid")
#define LFRFID_FILE_EXT ".rfid"

/* ---------------------------------------------------------------------------
 * Tables de configuration (extensibles)
 * -------------------------------------------------------------------------*/
/* Le tag NFC pointe toujours vers la page relais :
 *   RELAY_BASE_URL?chip=<15 chiffres>&site=<code>
 * (I-CAD n'accepte aucun pre-remplissage par l'URL : formulaire POST + captcha) */
typedef struct {
    const char* label; /* affiche sur le Flipper */
    const char* code; /* valeur du parametre "site=" (lu par la page relais) */
} Registry;

static const Registry registry_list[] = {
    {"I-CAD", "icad"},
    /* Ajoutez d'autres registres ici (meme code dans docs/index.html) */
};
#define REGISTRY_COUNT COUNT_OF(registry_list)

/* ---------------------------------------------------------------------------
 * Application
 * -------------------------------------------------------------------------*/
typedef enum {
    ViewMenu,
    ViewScan,
    ViewResult,
} AppView;

typedef enum {
    MenuIndexRegistry,
    MenuIndexRead,
    MenuIndexLoadFile,
} MenuIndex;

typedef enum {
    EventReadDone = 100,
    EventStartScan,
    EventLoadFile,
    EventCelebrateDone,
    EventBackToMenu,
} AppEvent;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    VariableItemList* menu;
    View* scan_view; /* ecran de lecture anime (chat / chien) */
    FuriTimer* anim_timer;
    Widget* widget;
    NotificationApp* notifications;

    ProtocolDict* dict;
    LFRFIDWorker* worker;
    bool reading;
    volatile ProtocolId read_protocol;

    Nfc* nfc;
    NfcDevice* nfc_device;
    NfcListener* listener;

    AppView current_view;
    uint8_t registry_index;

    char chip[32]; /* 15 chiffres (taille large pour -Wformat-truncation) */
    char url[256];

    bool celebrating; /* ecran confettis affiche */
    bool from_file; /* resultat issu d'un fichier .rfid enregistre */
    FuriString* file_path; /* dernier fichier choisi (le navigateur y revient) */
    char file_name[40];
} AnimalRfidApp;

/* LED verte + vibration courte */
static const NotificationSequence sequence_chip_found = {
    &message_green_255,
    &message_vibro_on,
    &message_delay_100,
    &message_vibro_off,
    &message_delay_500,
    &message_green_0,
    NULL,
};

/* ---------------------------------------------------------------------------
 * FDX-B : decodage du numero a 15 chiffres
 *
 * Donnees fournies par le protocole FDX-B du firmware (11 octets) :
 *   bits 0..37  : code national (38 bits, LSB en premier)
 *   bits 38..47 : code pays     (10 bits, LSB en premier)
 * -------------------------------------------------------------------------*/
static inline uint8_t data_bit(const uint8_t* data, size_t index) {
    return (data[index / 8] >> (7 - (index % 8))) & 1;
}

static void fdxb_decode(const uint8_t* data, uint16_t* country, uint64_t* national) {
    uint64_t n = 0;
    for(size_t i = 0; i < 38; i++) {
        n |= (uint64_t)data_bit(data, i) << i;
    }
    uint16_t c = 0;
    for(size_t i = 0; i < 10; i++) {
        c |= (uint16_t)data_bit(data, 38 + i) << i;
    }
    *national = n;
    *country = c;
}

/* ---------------------------------------------------------------------------
 * NFC : tag NTAG215 avec un enregistrement NDEF URI
 * -------------------------------------------------------------------------*/
#define NTAG215_PAGES       135
#define NTAG215_USER_FIRST  4
#define NTAG215_USER_LAST   129
#define NTAG215_USER_BYTES  ((NTAG215_USER_LAST - NTAG215_USER_FIRST + 1) * 4)

/* Construit le TLV NDEF (message + terminateur) dans out. Retourne la taille, 0 si trop long. */
static size_t ndef_build_uri_tlv(const char* url, uint8_t* out, size_t max) {
    static const struct {
        const char* prefix;
        uint8_t code;
    } prefixes[] = {
        {"https://www.", 0x02},
        {"http://www.", 0x01},
        {"https://", 0x04},
        {"http://", 0x03},
    };

    uint8_t code = 0x00;
    const char* rest = url;
    for(size_t i = 0; i < COUNT_OF(prefixes); i++) {
        size_t len = strlen(prefixes[i].prefix);
        if(strncmp(url, prefixes[i].prefix, len) == 0) {
            code = prefixes[i].code;
            rest = url + len;
            break;
        }
    }

    size_t rest_len = strlen(rest);
    size_t payload_len = 1 + rest_len;
    if(payload_len > 255) return 0; /* short record uniquement */
    size_t record_len = 3 + 1 + payload_len; /* header, type len, payload len, type 'U' */

    size_t pos = 0;
    size_t tlv_header = (record_len < 0xFF) ? 2 : 4;
    if(tlv_header + record_len + 1 > max) return 0;

    out[pos++] = 0x03; /* NDEF Message TLV */
    if(record_len < 0xFF) {
        out[pos++] = (uint8_t)record_len;
    } else {
        out[pos++] = 0xFF;
        out[pos++] = (uint8_t)(record_len >> 8);
        out[pos++] = (uint8_t)(record_len & 0xFF);
    }
    out[pos++] = 0xD1; /* MB | ME | SR | TNF=Well-known */
    out[pos++] = 0x01; /* type length */
    out[pos++] = (uint8_t)payload_len;
    out[pos++] = 'U'; /* URI record */
    out[pos++] = code;
    memcpy(&out[pos], rest, rest_len);
    pos += rest_len;
    out[pos++] = 0xFE; /* Terminator TLV */
    return pos;
}

static void ff_append_hex(FuriString* s, const uint8_t* data, size_t len) {
    for(size_t i = 0; i < len; i++) {
        furi_string_cat_printf(s, (i == 0) ? "%02X" : " %02X", data[i]);
    }
}

/* Ecrit un fichier .nfc (format Flipper v4) NTAG215 contenant l'URL.
 * Bonus : ce fichier peut aussi etre emule avec l'app NFC native. */
static bool nfc_write_tag_file(const char* url) {
    uint8_t pages[NTAG215_PAGES][4];
    memset(pages, 0, sizeof(pages));

    /* UID 7 octets : 0x04 (NXP) + 6 octets aleatoires */
    uint8_t uid[7];
    uid[0] = 0x04;
    furi_hal_random_fill_buf(&uid[1], 6);
    uint8_t bcc0 = 0x88 ^ uid[0] ^ uid[1] ^ uid[2];
    uint8_t bcc1 = uid[3] ^ uid[4] ^ uid[5] ^ uid[6];

    pages[0][0] = uid[0];
    pages[0][1] = uid[1];
    pages[0][2] = uid[2];
    pages[0][3] = bcc0;
    memcpy(pages[1], &uid[3], 4);
    pages[2][0] = bcc1;
    pages[2][1] = 0x48; /* internal */
    pages[2][2] = 0x00; /* lock 0 */
    pages[2][3] = 0x00; /* lock 1 */
    /* Capability Container : NDEF v1.0, 496 octets, lecture/ecriture libre */
    pages[3][0] = 0xE1;
    pages[3][1] = 0x10;
    pages[3][2] = 0x3E;
    pages[3][3] = 0x00;

    uint8_t* user = &pages[NTAG215_USER_FIRST][0];
    if(ndef_build_uri_tlv(url, user, NTAG215_USER_BYTES) == 0) {
        FURI_LOG_E(TAG, "URL trop longue");
        return false;
    }

    /* Pages de configuration NTAG215 */
    static const uint8_t cfg[5][4] = {
        {0x00, 0x00, 0x00, 0xBD}, /* 130 : dynamic lock */
        {0x04, 0x00, 0x00, 0xFF}, /* 131 : CFG0 (AUTH0=FF : pas de mot de passe) */
        {0x00, 0x05, 0x00, 0x00}, /* 132 : CFG1 */
        {0x00, 0x00, 0x00, 0x00}, /* 133 : PWD */
        {0x00, 0x00, 0x00, 0x00}, /* 134 : PACK */
    };
    memcpy(pages[130], cfg, sizeof(cfg));

    FuriString* s = furi_string_alloc();
    furi_string_cat_str(s, "Filetype: Flipper NFC device\nVersion: 4\n");
    furi_string_cat_str(s, "Device type: NTAG/Ultralight\nUID: ");
    ff_append_hex(s, uid, sizeof(uid));
    furi_string_cat_str(s, "\nATQA: 00 44\nSAK: 00\n");
    furi_string_cat_str(s, "Data format version: 2\nNTAG/Ultralight type: NTAG215\n");
    furi_string_cat_str(s, "Signature: ");
    uint8_t zeros[32] = {0};
    ff_append_hex(s, zeros, sizeof(zeros));
    furi_string_cat_str(s, "\nMifare version: 00 04 04 02 01 00 11 03\n");
    for(int i = 0; i < 3; i++) {
        furi_string_cat_printf(s, "Counter %d: 0\nTearing %d: 00\n", i, i);
    }
    furi_string_cat_printf(s, "Pages total: %d\nPages read: %d\n", NTAG215_PAGES, NTAG215_PAGES);
    for(int i = 0; i < NTAG215_PAGES; i++) {
        furi_string_cat_printf(s, "Page %d: ", i);
        ff_append_hex(s, pages[i], 4);
        furi_string_cat_str(s, "\n");
    }
    furi_string_cat_str(s, "Failed authentication attempts: 0\n");

    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_simply_mkdir(storage, STORAGE_APP_DATA_PATH_PREFIX);
    File* file = storage_file_alloc(storage);
    bool ok = false;
    if(storage_file_open(file, NFC_TAG_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        size_t len = furi_string_size(s);
        ok = storage_file_write(file, furi_string_get_cstr(s), len) == len;
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    furi_string_free(s);
    return ok;
}

static NfcCommand nfc_listener_cb(NfcGenericEvent event, void* context) {
    UNUSED(event);
    UNUSED(context);
    return NfcCommandContinue;
}

static void nfc_emulation_stop(AnimalRfidApp* app) {
    if(app->listener) {
        nfc_listener_stop(app->listener);
        nfc_listener_free(app->listener);
        app->listener = NULL;
        notification_message(app->notifications, &sequence_blink_stop);
    }
    if(app->nfc_device) {
        nfc_device_free(app->nfc_device);
        app->nfc_device = NULL;
    }
}

static void build_url(AnimalRfidApp* app) {
    snprintf(
        app->url,
        sizeof(app->url),
        "%s?chip=%s&site=%s",
        RELAY_BASE_URL,
        app->chip,
        registry_list[app->registry_index].code);
}

static bool nfc_emulation_start(AnimalRfidApp* app) {
    nfc_emulation_stop(app);
    build_url(app);
    FURI_LOG_I(TAG, "URL NFC : %s", app->url);

    if(!nfc_write_tag_file(app->url)) return false;

    app->nfc_device = nfc_device_alloc();
    if(!nfc_device_load(app->nfc_device, NFC_TAG_PATH)) {
        FURI_LOG_E(TAG, "Chargement du tag NFC impossible");
        nfc_device_free(app->nfc_device);
        app->nfc_device = NULL;
        return false;
    }

    const NfcDeviceData* data = nfc_device_get_data(app->nfc_device, NfcProtocolMfUltralight);
    app->listener = nfc_listener_alloc(app->nfc, NfcProtocolMfUltralight, data);
    nfc_listener_start(app->listener, nfc_listener_cb, app);
    notification_message(app->notifications, &sequence_blink_start_magenta);
    return true;
}

/* ---------------------------------------------------------------------------
 * LF RFID
 * -------------------------------------------------------------------------*/
static void lfrfid_read_cb(LFRFIDWorkerReadResult result, ProtocolId protocol, void* context) {
    AnimalRfidApp* app = context;
    if(result == LFRFIDWorkerReadDone) {
        app->read_protocol = protocol;
        view_dispatcher_send_custom_event(app->view_dispatcher, EventReadDone);
    }
}

static void lfrfid_read_stop(AnimalRfidApp* app) {
    if(app->reading) {
        lfrfid_worker_stop(app->worker);
        app->reading = false;
        notification_message(app->notifications, &sequence_blink_stop);
    }
}

/* ---------------------------------------------------------------------------
 * Animation de lecture : un chat qui balance la tete, puis un chien qui
 * hoche la tete en haletant, en alternance, avec des empreintes qui defilent.
 * -------------------------------------------------------------------------*/
typedef struct {
    uint32_t frame;
    bool celebrate; /* true = ecran confettis "Trouve !" */
    char chip[16];
} ScanModel;

#define ANIM_TICK_MS      140 /* ~7 images / seconde : fluide sans gener la lecture LF */
#define ANIM_PHASE_FRAMES 18 /* ~2,5 s par animal */
#define ANIM_DROP_FRAMES  3 /* chute + rebond a l'arrivee de chaque animal */
#define CONFETTI_FRAMES   18 /* ~2,5 s de confettis avant l'ecran resultat */
#define CONFETTI_BURST    28 /* confettis de l'explosion */
#define CONFETTI_RAIN     22 /* confettis qui tombent du haut */

static const int8_t anim_wobble[16] = {0, 1, 2, 3, 3, 2, 1, 0, 0, -1, -2, -3, -3, -2, -1, 0};
static const int8_t anim_bob[8] = {0, -1, -2, -3, -3, -2, -1, 0};

/* Triangle plein : segments de l'apex vers chaque point de la base */
static void draw_filled_tri(Canvas* c, int ax, int ay, int bx, int by, int ex, int ey) {
    int dx = ex - bx, dy = ey - by;
    int steps = MAX(dx < 0 ? -dx : dx, dy < 0 ? -dy : dy);
    if(steps == 0) steps = 1;
    for(int i = 0; i <= steps; i++) {
        canvas_draw_line(c, ax, ay, bx + dx * i / steps, by + dy * i / steps);
    }
}

static void draw_head_base(Canvas* c, int cx, int cy, int r) {
    canvas_set_color(c, ColorWhite);
    canvas_draw_disc(c, cx, cy, r);
    canvas_set_color(c, ColorBlack);
    canvas_draw_circle(c, cx, cy, r);
}

static void draw_cat(Canvas* c, int cx, int cy, uint32_t f) {
    const int r = 13;
    int tilt = anim_wobble[f % 16]; /* -3..3 : la tete penche */
    bool twitch = (f % 24) >= 20; /* l'oreille gauche frissonne */

    /* Oreilles pointues (dessinees avant la tete) */
    draw_filled_tri(
        c, cx - 9 - (twitch ? 2 : 0), cy - 20 + tilt + (twitch ? 3 : 0), cx - 13, cy - 4, cx - 2, cy - 12);
    draw_filled_tri(c, cx + 9, cy - 20 - tilt, cx + 13, cy - 4, cx + 2, cy - 12);
    draw_head_base(c, cx, cy, r);

    /* Yeux en amande avec pupille fendue qui suit le mouvement */
    bool blink = (f % 30) >= 27;
    int look = (tilt > 1) ? 1 : ((tilt < -1) ? -1 : 0);
    for(int side = -1; side <= 1; side += 2) {
        int ex = cx + side * 5;
        int ey = cy - 2 + (side < 0 ? tilt : -tilt) / 2;
        if(blink) {
            canvas_draw_line(c, ex - 2, ey, ex + 2, ey);
        } else {
            canvas_draw_disc(c, ex, ey, 2);
            canvas_set_color(c, ColorWhite);
            canvas_draw_line(c, ex + look, ey - 1, ex + look, ey + 1);
            canvas_set_color(c, ColorBlack);
        }
    }

    /* Nez + bouche en "w" */
    canvas_draw_line(c, cx - 1, cy + 3, cx + 1, cy + 3);
    canvas_draw_line(c, cx, cy + 4, cx, cy + 5);
    canvas_draw_line(c, cx, cy + 5, cx - 2, cy + 7);
    canvas_draw_line(c, cx - 2, cy + 7, cx - 4, cy + 6);
    canvas_draw_line(c, cx, cy + 5, cx + 2, cy + 7);
    canvas_draw_line(c, cx + 2, cy + 7, cx + 4, cy + 6);

    /* Moustaches qui fremissent */
    int w = (f / 2) % 2;
    canvas_draw_line(c, cx - 7, cy + 3, cx - 19, cy + 1 - w);
    canvas_draw_line(c, cx - 7, cy + 5, cx - 19, cy + 6 + w);
    canvas_draw_line(c, cx + 7, cy + 3, cx + 19, cy + 1 - w);
    canvas_draw_line(c, cx + 7, cy + 5, cx + 19, cy + 6 + w);
}

static void draw_dog(Canvas* c, int cx, int cy, uint32_t f) {
    const int r = 13;
    static const int8_t flap[4] = {0, 2, 4, 2};

    draw_head_base(c, cx, cy, r);

    /* Oreilles tombantes qui battent en opposition */
    canvas_draw_rbox(c, cx - r - 4, cy - 10 + flap[f % 4], 8, 18, 3);
    canvas_draw_rbox(c, cx + r - 3, cy - 10 + flap[(f + 2) % 4], 8, 18, 3);

    /* Yeux ronds avec reflet */
    bool blink = (f % 34) >= 31;
    for(int side = -1; side <= 1; side += 2) {
        int ex = cx + side * 5;
        int ey = cy - 3;
        if(blink) {
            canvas_draw_line(c, ex - 2, ey, ex + 2, ey);
        } else {
            canvas_draw_disc(c, ex, ey, 2);
            canvas_set_color(c, ColorWhite);
            canvas_draw_dot(c, ex - 1, ey - 1);
            canvas_set_color(c, ColorBlack);
        }
    }

    /* Museau + truffe */
    canvas_draw_rframe(c, cx - 6, cy + 1, 13, 9, 4);
    canvas_draw_rbox(c, cx - 3, cy + 1, 7, 4, 1);
    canvas_draw_line(c, cx, cy + 5, cx, cy + 7);
    canvas_draw_line(c, cx, cy + 7, cx - 3, cy + 8);
    canvas_draw_line(c, cx, cy + 7, cx + 3, cy + 8);

    /* Langue qui halete */
    int pant = (f % 2) ? 4 : 1;
    canvas_set_color(c, ColorWhite);
    canvas_draw_rbox(c, cx - 2, cy + 8, 5, 4 + pant, 2);
    canvas_set_color(c, ColorBlack);
    canvas_draw_rframe(c, cx - 2, cy + 8, 5, 4 + pant, 2);
    canvas_draw_line(c, cx, cy + 9, cx, cy + 9 + pant);
}

static void draw_paw(Canvas* c, int x, int y) {
    canvas_draw_rbox(c, x - 1, y, 4, 3, 1);
    canvas_draw_dot(c, x - 2, y - 2);
    canvas_draw_dot(c, x, y - 3);
    canvas_draw_dot(c, x + 2, y - 3);
    canvas_draw_dot(c, x + 4, y - 2);
}

/* Un confetti : petit trait qui tourne sur lui-meme, ou carre 2x2 */
static void draw_confetto(Canvas* c, int x, int y, int spin, bool square) {
    if(square) {
        canvas_draw_box(c, x, y, 2, 2);
        return;
    }
    switch(spin % 4) {
    case 0:
        canvas_draw_line(c, x - 1, y, x + 1, y);
        break;
    case 1:
        canvas_draw_line(c, x - 1, y + 1, x + 1, y - 1);
        break;
    case 2:
        canvas_draw_line(c, x, y - 1, x, y + 1);
        break;
    default:
        canvas_draw_line(c, x - 1, y - 1, x + 1, y + 1);
        break;
    }
}

static void draw_celebration(Canvas* canvas, ScanModel* m) {
    int t = (int)m->frame;

    /* Deux canons a confettis dans les coins du bas, avec gravite */
    for(int i = 0; i < CONFETTI_BURST; i++) {
        int side = (i % 2) ? 1 : -1; /* gauche / droite */
        int n = i / 2;
        int vx = 1 + (n * 3) % 5; /* 1..5 px / image vers le centre */
        int vy = -6 - (n * 7) % 6; /* -6..-11 px / image vers le haut */
        int te = t - (n % 4); /* tirs decales dans le temps */
        if(te < 0) continue;
        int x0 = (side < 0) ? 2 : 125;
        int x = x0 - side * vx * te;
        int y = 63 + vy * te + te * (te + 1) / 2;
        if(x < -2 || x > 129 || y > 65 || y < -2) continue;
        draw_confetto(canvas, x, y, te + i, (i % 5) == 0);
    }

    /* Pluie continue depuis le haut, qui ondule */
    for(int i = 0; i < CONFETTI_RAIN; i++) {
        int x = (i * 29 + 5) % 128 + anim_wobble[(t * 2 + i) % 16];
        int y = ((i * 11) % 72 + (3 + i % 3) * t) % 72 - 6;
        draw_confetto(canvas, x, y, t + i * 3, (i % 4) == 1);
    }

    /* Encadre central (apparait avec un petit "pop") */
    int grow = (t < 2) ? (2 - t) * 6 : 0;
    int bx = 16 + grow, by = 17 + grow / 2, bw = 96 - grow * 2, bh = 30 - grow;
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_rbox(canvas, bx - 1, by - 1, bw + 2, bh + 2, 4);
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_rframe(canvas, bx, by, bw, bh, 4);
    if(t >= 2) {
        canvas_draw_rframe(canvas, bx + 2, by + 2, bw - 4, bh - 4, 3);
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, by + 5, AlignCenter, AlignTop, "TROUVE !");
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, 64, by + 17, AlignCenter, AlignTop, m->chip);
    }
}

static void scan_draw_cb(Canvas* canvas, void* model) {
    ScanModel* m = model;
    uint32_t f = m->frame;
    uint32_t k = f % ANIM_PHASE_FRAMES;

    if(m->celebrate) {
        canvas_clear(canvas);
        canvas_set_color(canvas, ColorBlack);
        draw_celebration(canvas, m);
        return;
    }
    bool is_dog = ((f / ANIM_PHASE_FRAMES) % 2) == 1;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    canvas_set_font(canvas, FontSecondary);

    /* Position de la tete : arrivee en chute + rebond, puis mouvement propre */
    int cx = 64, cy = 33;
    if(k < ANIM_DROP_FRAMES) {
        cy -= (int)(ANIM_DROP_FRAMES - k) * 14;
    } else if(k == ANIM_DROP_FRAMES) {
        cy += 2; /* ecrasement a l'atterrissage */
    } else if(is_dog) {
        cy += anim_bob[f % 8]; /* hochement rapide */
        cx += anim_wobble[(f * 2) % 16] / 2;
    } else {
        cx += anim_wobble[f % 16] * 2; /* balancement lateral */
        cy += anim_bob[(f / 2) % 8] / 2;
    }

    if(is_dog) {
        draw_dog(canvas, cx, cy, f);
    } else {
        draw_cat(canvas, cx, cy, f);
    }

    /* Titre avec points animes, dessine par-dessus (la tete tombe derriere) */
    char title[32] = "Approchez la puce";
    for(uint32_t i = 0; i < (f / 2) % 4; i++) strlcat(title, ".", sizeof(title));
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_box(canvas, 0, 0, 128, 10);
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_str_aligned(canvas, 64, 0, AlignCenter, AlignTop, title);

    /* Bulle "Miaou !" / "Wouf !" au milieu de chaque phase */
    if(k >= 7 && k < 13) {
        const char* cry = is_dog ? "Wouf!" : "Miaou!";
        canvas_draw_str(canvas, cx + 21, cy - 9, cry);
    }

    /* Empreintes qui defilent en bas */
    for(int i = 0; i < 10; i++) {
        int x = (int)((i * 16 + f * 3) % 160) - 16;
        int y = (i % 2) ? 58 : 61;
        draw_paw(canvas, x, y);
    }
}

static void anim_timer_cb(void* context) {
    AnimalRfidApp* app = context;
    bool done = false;
    with_view_model(
        app->scan_view,
        ScanModel * m,
        {
            m->frame++;
            done = m->celebrate && (m->frame == CONFETTI_FRAMES);
        },
        true);
    if(done) view_dispatcher_send_custom_event(app->view_dispatcher, EventCelebrateDone);
}

/* OK pendant les confettis : passer directement au resultat */
static bool scan_input_cb(InputEvent* event, void* context) {
    AnimalRfidApp* app = context;
    if(app->celebrating && event->key == InputKeyOk && event->type == InputTypeShort) {
        view_dispatcher_send_custom_event(app->view_dispatcher, EventCelebrateDone);
        return true;
    }
    return false; /* Retour -> navigation (menu) */
}

static void scan_reset_model(AnimalRfidApp* app, bool celebrate) {
    with_view_model(
        app->scan_view,
        ScanModel * m,
        {
            m->frame = 0;
            m->celebrate = celebrate;
            strlcpy(m->chip, app->chip, sizeof(m->chip));
        },
        true);
}

static void scan_enter_cb(void* context) {
    AnimalRfidApp* app = context;
    furi_timer_start(app->anim_timer, ANIM_TICK_MS);
}

static void scan_exit_cb(void* context) {
    AnimalRfidApp* app = context;
    furi_timer_stop(app->anim_timer);
}

/* ---------------------------------------------------------------------------
 * Ecrans
 * -------------------------------------------------------------------------*/
static void show_menu(AnimalRfidApp* app) {
    lfrfid_read_stop(app);
    nfc_emulation_stop(app);
    app->celebrating = false;
    app->current_view = ViewMenu;
    view_dispatcher_switch_to_view(app->view_dispatcher, ViewMenu);
}

static void start_scan(AnimalRfidApp* app) {
    nfc_emulation_stop(app);
    lfrfid_read_stop(app);

    app->celebrating = false;
    scan_reset_model(app, false);
    app->current_view = ViewScan;
    view_dispatcher_switch_to_view(app->view_dispatcher, ViewScan);

    app->read_protocol = PROTOCOL_NO;
    lfrfid_worker_read_start(app->worker, LFRFIDWorkerReadTypeAuto, lfrfid_read_cb, app);
    app->reading = true;
    notification_message(app->notifications, &sequence_blink_start_cyan);
}

static void result_button_cb(GuiButtonType button, InputType type, void* context) {
    AnimalRfidApp* app = context;
    if(type != InputTypeShort) return;
    if(button == GuiButtonTypeRight) {
        view_dispatcher_send_custom_event(
            app->view_dispatcher, app->from_file ? EventLoadFile : EventStartScan);
    } else if(button == GuiButtonTypeLeft) {
        view_dispatcher_send_custom_event(app->view_dispatcher, EventBackToMenu);
    }
}

static void show_result(AnimalRfidApp* app) {
    ProtocolId protocol = app->read_protocol;
    lfrfid_read_stop(app);

    Widget* w = app->widget;
    widget_reset(w);

    char line[64];
    widget_add_string_element(
        w,
        64,
        0,
        AlignCenter,
        AlignTop,
        FontSecondary,
        app->from_file ? app->file_name : registry_list[app->registry_index].label);

    /* Comparaison par NOM et non par ID : l'ordre de l'enum des protocoles
     * change selon le firmware (OFW / Momentum / Unleashed / versions), alors
     * que le nom "FDX-B" reste stable. */
    const char* proto_name =
        (protocol != PROTOCOL_NO) ? protocol_dict_get_name(app->dict, protocol) : NULL;
    bool is_fdxb = proto_name && (strcmp(proto_name, "FDX-B") == 0) &&
                   protocol_dict_get_data_size(app->dict, protocol) >= 6;

    if(is_fdxb) {
        size_t size = protocol_dict_get_data_size(app->dict, protocol);
        uint8_t data[16] = {0};
        if(size > sizeof(data)) size = sizeof(data);
        protocol_dict_get_data(app->dict, protocol, data, size);

        uint16_t country;
        uint64_t national;
        fdxb_decode(data, &country, &national);
        snprintf(app->chip, sizeof(app->chip), "%03u%012llu", country, (unsigned long long)national);

        notification_message(app->notifications, &sequence_chip_found);

        widget_add_string_element(w, 64, 12, AlignCenter, AlignTop, FontPrimary, app->chip);
        snprintf(line, sizeof(line), "Pays %03u  ID %012llu", country, (unsigned long long)national);
        widget_add_string_element(w, 64, 25, AlignCenter, AlignTop, FontSecondary, line);

        if(nfc_emulation_start(app)) {
            widget_add_string_element(
                w, 64, 37, AlignCenter, AlignTop, FontSecondary, "NFC actif > telephone");
        } else {
            widget_add_string_element(
                w, 64, 37, AlignCenter, AlignTop, FontSecondary, "Erreur emulation NFC");
        }
    } else {
        /* Autre protocole (puce non animale) */
        app->chip[0] = '\0';
        notification_message(app->notifications, &sequence_error);
        snprintf(line, sizeof(line), "Pas FDX-B : %s", protocol_dict_get_name(app->dict, protocol));
        widget_add_string_element(w, 64, 14, AlignCenter, AlignTop, FontPrimary, "Puce non animale");
        widget_add_string_element(w, 64, 28, AlignCenter, AlignTop, FontSecondary, line);
    }

    widget_add_button_element(w, GuiButtonTypeLeft, "Menu", result_button_cb, app);
    widget_add_button_element(
        w, GuiButtonTypeRight, app->from_file ? "Autre" : "Relire", result_button_cb, app);

    if(is_fdxb) {
        /* Puce trouvee : confettis d'abord, puis l'ecran resultat (EventCelebrateDone) */
        app->celebrating = true;
        scan_reset_model(app, true);
        app->current_view = ViewScan;
        view_dispatcher_switch_to_view(app->view_dispatcher, ViewScan);
        furi_timer_start(app->anim_timer, ANIM_TICK_MS);
    } else {
        app->current_view = ViewResult;
        view_dispatcher_switch_to_view(app->view_dispatcher, ViewResult);
    }
}

/* ---------------------------------------------------------------------------
 * Chargement d'un signal deja enregistre (fichiers .rfid de /ext/lfrfid)
 * -------------------------------------------------------------------------*/
static void load_from_file(AnimalRfidApp* app) {
    lfrfid_read_stop(app);
    nfc_emulation_stop(app);

    DialogsFileBrowserOptions options;
    dialog_file_browser_set_basic_options(&options, LFRFID_FILE_EXT, NULL);
    options.base_path = LFRFID_FOLDER;
    options.hide_ext = true;

    DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
    bool selected =
        dialog_file_browser_show(dialogs, app->file_path, app->file_path, &options);
    furi_record_close(RECORD_DIALOGS);

    if(!selected) {
        /* Annule : retour a l'ecran precedent (menu) */
        show_menu(app);
        return;
    }

    FuriString* name = furi_string_alloc();
    path_extract_filename(app->file_path, name, true);
    strlcpy(app->file_name, furi_string_get_cstr(name), sizeof(app->file_name));
    furi_string_free(name);

    ProtocolId protocol =
        lfrfid_dict_file_load(app->dict, furi_string_get_cstr(app->file_path));
    if(protocol == PROTOCOL_NO) {
        notification_message(app->notifications, &sequence_error);
        Widget* w = app->widget;
        widget_reset(w);
        widget_add_string_element(w, 64, 4, AlignCenter, AlignTop, FontPrimary, "Fichier illisible");
        widget_add_string_element(w, 64, 20, AlignCenter, AlignTop, FontSecondary, app->file_name);
        widget_add_button_element(w, GuiButtonTypeLeft, "Menu", result_button_cb, app);
        widget_add_button_element(w, GuiButtonTypeRight, "Autre", result_button_cb, app);
        app->from_file = true;
        app->current_view = ViewResult;
        view_dispatcher_switch_to_view(app->view_dispatcher, ViewResult);
        return;
    }

    app->from_file = true;
    app->read_protocol = protocol;
    show_result(app);
}

/* ---------------------------------------------------------------------------
 * Menu
 * -------------------------------------------------------------------------*/
static void registry_changed(VariableItem* item) {
    AnimalRfidApp* app = variable_item_get_context(item);
    app->registry_index = variable_item_get_current_value_index(item);
    variable_item_set_current_value_text(item, registry_list[app->registry_index].label);
}

static void menu_enter_cb(void* context, uint32_t index) {
    AnimalRfidApp* app = context;
    if(index == MenuIndexRead) {
        view_dispatcher_send_custom_event(app->view_dispatcher, EventStartScan);
    } else if(index == MenuIndexLoadFile) {
        view_dispatcher_send_custom_event(app->view_dispatcher, EventLoadFile);
    }
}

/* ---------------------------------------------------------------------------
 * ViewDispatcher callbacks
 * -------------------------------------------------------------------------*/
static bool custom_event_cb(void* context, uint32_t event) {
    AnimalRfidApp* app = context;
    switch(event) {
    case EventReadDone:
        if(app->current_view == ViewScan && app->reading) show_result(app);
        return true;
    case EventStartScan:
        app->from_file = false;
        start_scan(app);
        return true;
    case EventLoadFile:
        load_from_file(app);
        return true;
    case EventCelebrateDone:
        if(app->celebrating) {
            app->celebrating = false;
            app->current_view = ViewResult;
            view_dispatcher_switch_to_view(app->view_dispatcher, ViewResult);
        }
        return true;
    case EventBackToMenu:
        show_menu(app);
        return true;
    default:
        return false;
    }
}

static bool navigation_cb(void* context) {
    AnimalRfidApp* app = context;
    if(app->current_view == ViewMenu) {
        view_dispatcher_stop(app->view_dispatcher);
    } else {
        show_menu(app);
    }
    return true;
}

/* ---------------------------------------------------------------------------
 * Alloc / free
 * -------------------------------------------------------------------------*/
static AnimalRfidApp* app_alloc(void) {
    AnimalRfidApp* app = malloc(sizeof(AnimalRfidApp));
    memset(app, 0, sizeof(AnimalRfidApp));

    app->gui = furi_record_open(RECORD_GUI);
    app->notifications = furi_record_open(RECORD_NOTIFICATION);

    app->dict = protocol_dict_alloc(lfrfid_protocols, LFRFIDProtocolMax);
    app->worker = lfrfid_worker_alloc(app->dict);
    lfrfid_worker_start_thread(app->worker);

    app->nfc = nfc_alloc();
    app->file_path = furi_string_alloc_set(LFRFID_FOLDER);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, custom_event_cb);
    view_dispatcher_set_navigation_event_callback(app->view_dispatcher, navigation_cb);
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    /* Menu */
    app->menu = variable_item_list_alloc();
    VariableItem* item;

    item = variable_item_list_add(app->menu, "Site", REGISTRY_COUNT, registry_changed, app);
    variable_item_set_current_value_index(item, app->registry_index);
    variable_item_set_current_value_text(item, registry_list[app->registry_index].label);

    variable_item_list_add(app->menu, ">> Lire la puce <<", 0, NULL, app);
    variable_item_list_add(app->menu, ">> Signal enregistre <<", 0, NULL, app);
    variable_item_list_set_enter_callback(app->menu, menu_enter_cb, app);

    view_dispatcher_add_view(
        app->view_dispatcher, ViewMenu, variable_item_list_get_view(app->menu));

    /* Ecran de lecture anime */
    app->scan_view = view_alloc();
    view_allocate_model(app->scan_view, ViewModelTypeLocking, sizeof(ScanModel));
    view_set_context(app->scan_view, app);
    view_set_draw_callback(app->scan_view, scan_draw_cb);
    view_set_input_callback(app->scan_view, scan_input_cb);
    view_set_enter_callback(app->scan_view, scan_enter_cb);
    view_set_exit_callback(app->scan_view, scan_exit_cb);
    app->anim_timer = furi_timer_alloc(anim_timer_cb, FuriTimerTypePeriodic, app);
    view_dispatcher_add_view(app->view_dispatcher, ViewScan, app->scan_view);

    app->widget = widget_alloc();
    view_dispatcher_add_view(app->view_dispatcher, ViewResult, widget_get_view(app->widget));

    return app;
}

static void app_free(AnimalRfidApp* app) {
    lfrfid_read_stop(app);
    nfc_emulation_stop(app);

    view_dispatcher_remove_view(app->view_dispatcher, ViewMenu);
    view_dispatcher_remove_view(app->view_dispatcher, ViewScan);
    view_dispatcher_remove_view(app->view_dispatcher, ViewResult);
    variable_item_list_free(app->menu);
    furi_timer_stop(app->anim_timer);
    furi_timer_free(app->anim_timer);
    view_free(app->scan_view);
    widget_free(app->widget);
    view_dispatcher_free(app->view_dispatcher);

    nfc_free(app->nfc);
    furi_string_free(app->file_path);

    lfrfid_worker_stop_thread(app->worker);
    lfrfid_worker_free(app->worker);
    protocol_dict_free(app->dict);

    furi_record_close(RECORD_NOTIFICATION);
    furi_record_close(RECORD_GUI);
    free(app);
}

int32_t animal_rfid_app(void* p) {
    UNUSED(p);
    AnimalRfidApp* app = app_alloc();
    app->current_view = ViewMenu;
    view_dispatcher_switch_to_view(app->view_dispatcher, ViewMenu);
    view_dispatcher_run(app->view_dispatcher);
    app_free(app);
    return 0;
}
