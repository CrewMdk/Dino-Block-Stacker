#include "ta_cycle_counter.h"

/* Independent party rooms: legacy accounts/ratings and two-player rooms retain
   their existing protocol. All remote boards are presentation-only. */
extern "C" {
#include "ta_vs_party.h"
}
#include "ta_vs_party_view.h"

static TaVsParty party;
static bool partyReplayPending;
static TaVsUdp partyTransport;
static TaVsPictureRx partyPictures[4];
static uint32_t partyRemote[4], partyViewRevision;
static TaPartyVisual partyDisplay;
static uint32_t partyAddress;
static uint16_t partyPort;
static uint32_t partyAccountAt;

static int partyPump(void) {
    N7_TICK(partyNetwork);
    uint32_t now = GetTickCount();
    if (transport.opened && publicMode && (uint32_t)(now - partyAccountAt) >= 50u) {
        partyAccountAt = now;
        pump(false);
    }
    if (game.sendContext == &party && party.phase == 2) {
        int r = ta_vs_local_flush(&game);
        if (r)
            return r;
    }
    for (unsigned k = 0; k < 24; k++) {
        uint8_t b[TA_PARTY_BYTES];
        uint32_t from;
        uint16_t port;
        int n = ta_vs_udp_receive_any(&partyTransport, b, sizeof b, &from, &port);
        if (!n)
            break;
        if (n < 0) {
            if (n == -WSAEMSGSIZE)
                continue;
            return n;
        }
        if (from != partyAddress || port != partyPort)
            continue;
        int r = ta_vs_party_receive(&party, now, b, (size_t)n);
        if (r == TA_VS_CONFLICT || r == TA_VS_IDENTITY_MISMATCH || r <= -300)
            return r;
    }
    for (unsigned k = 0; k < 8; k++) {
        uint8_t b[TA_PARTY_BYTES];
        size_t n = ta_vs_party_packet(&party, now, b, sizeof b);
        if (!n)
            break;
        int r = ta_vs_udp_send_to(&partyTransport, partyAddress, partyPort, b, n);
        if (r < 0)
            return r;
    }
    if ((uint32_t)(now - party.lastServer) > 15000u)
        return -10060;
    for (unsigned s = 0; s < 4; s++) {
        if (s != party.self && (party.members & (1u << s))) {
            size_t bytes;
            uint32_t revision;
            const uint8_t* p = ta_vs_remote_snapshot(party.peer + s, &bytes, &revision);
            if (p && revision != partyRemote[s]) {
                partyRemote[s] = revision;
                if (ta_vs_picture_receive(partyPictures + s, p, bytes))
                    return TA_VS_BAD_PACKET;
            }
        }
    }
    N7_ADD(partyNetwork, 0);
    return 0;
}

static void partyClose(void) {
    partyReplayPending = false;
    TA_Video_SetPartyOverlay(NULL, 0);
    ta_vs_local_bind(NULL);
    game.active = 0;
    if (partyTransport.opened && party.haveCookie) {
        party.leaving = 1;
        party.error = 0;
        for (unsigned k = 0; k < 3; k++) {
            uint8_t b[TA_PARTY_BYTES];
            size_t n = ta_vs_party_packet(&party, GetTickCount(), b, sizeof b);
            if (n)
                ta_vs_udp_send_to(&partyTransport, partyAddress, partyPort, b, n);
        }
    }
    ta_vs_udp_close(&partyTransport);
    releaseGame();
}

static bool partyLinksReady(void) {
    for (unsigned s = 0; s < 4; s++) {
        if (s != party.self && (party.members & party.present & (1u << s)) && !ta_vs_ready(party.peer + s))
            return false;
    }
    return true;
}

static int partyReceiveAttacks(void* context, uint8_t* w, size_t n) {
    return ta_vs_party_deliver((TaVsParty*)context, w, n);
}

static int partyLoad(const uint8_t* rom, unsigned bytes) {
    Snes* s = snes_init();
    if (!s)
        return TA_VS_BAD_ARGUMENT;
    game.s = s;
    if (!snes_loadRom(s, rom, bytes) || !ta_native_init(rom, bytes))
        return TA_VS_BAD_ARGUMENT;
    snes_setPixelFormat(s, pixelFormatXRGB);
    bool hit = readRoundTemplate(party.speed, ownCharacter);
    if (ta_vs_start_load(hit ? roundStart : menuStart, s))
        return TA_VS_BAD_ARGUMENT;
    uint32_t drawn = 0;
    for (unsigned frame = hit ? 2425 : 1840; frame < TA_VS_OPTIONS_SETUP_FRAMES; frame++) {
        uint16_t pads[2];
        TA_Input_Poll(pads);
        if ((pads[0] & 12) == 12)
            return TA_VS_CONFLICT;
        int r = partyPump();
        if (r)
            return r;
        if (party.phase == 3 || party.phase == 0)
            return TA_VS_CONFLICT;
        if (frame == 2425 && ta_vs_start_seed(s, party.seed))
            return TA_VS_CONFLICT;
        for (unsigned p = 0; p < 2; p++) {
            unsigned buttons = frame < 2425 ? ta_vs_setup_options(frame, p, party.speed, ownCharacter) : 0;
            for (unsigned b = 0; b < 12; b++)
                snes_setButtonState(s, p + 1, b, (buttons >> b) & 1);
        }
        s->ppu->noPixels = frame + 1 < TA_VS_OPTIONS_SETUP_FRAMES;
        snes_runFrame(s);
        snes_setSamples(s, audio, 800);
        uint32_t now = GetTickCount();
        if ((uint32_t)(now - drawn) > 80) {
            caption("PREPARATE PARA LA PARTIDA", "PREPARANDO TU TABLERO", true);
            drawn = now;
        }
    }
    s->ppu->noPixels = false;
    if (word(s->ram, 0x2a8) != 2 || s->ppu->mode != 2 || word(s->ram, 0x2ac) != party.speed ||
        word(s->ram, 0x2ae) != party.speed || word(s->ram, 0x2ba) != ta_vs_character_stage(ownCharacter))
        return TA_VS_CONFLICT;
    ta_vs_local_init(&game, s, NULL, party.seed);
    game.sendContext = &party;
    game.selectTarget = ta_vs_party_target;
    game.sendAttack = ta_vs_party_attack_to;
    game.receiveAttacks = partyReceiveAttacks;
    while (!partyLinksReady()) {
        int r = partyPump();
        if (r)
            return r;
        if (party.phase == 3 || party.phase == 0)
            return TA_VS_CONFLICT;
        uint16_t pads[2];
        TA_Input_Poll(pads);
        if ((pads[0] & 12) == 12)
            return TA_VS_CONFLICT;
        caption("PREPARATE PARA LA PARTIDA", "CONECTANDO A TODOS LOS JUGADORES", true);
    }
    party.flags |= 2;
    party.requestSent = 0;
    while (party.phase == 1) {
        int r = partyPump();
        if (r)
            return r;
        uint16_t pads[2];
        TA_Input_Poll(pads);
        if ((pads[0] & 12) == 12)
            return TA_VS_CONFLICT;
        caption("PREPARATE PARA LA PARTIDA", "CARGANDO TABLEROS DE JUGADORES", true);
    }
    if (party.phase != 2)
        return TA_VS_CONFLICT;
    ta_vs_local_bind(&game);
    return 0;
}

static bool partyDisplayUpdate(unsigned& state, unsigned& target) {
    unsigned next = ta_vs_party_next_target(&party);
    if (state != party.revision || target != next) {
        ta_party_labels(overlay, &party);
        ++partyViewRevision;
        state = party.revision;
        target = next;
    }
    partyDisplay.members = party.members;
    partyDisplay.self = party.self;
    partyDisplay.mode = party.mode;
    partyDisplay.roster = overlay;
    partyDisplay.rosterRevision = partyViewRevision;
    for (unsigned s = 0; s < 4; s++) {
        partyDisplay.pixels[s] = partyPictures[s].pixels;
        partyDisplay.revision[s] = partyPictures[s].updates;
    }
    return TA_Video_SetPartyVisual(&partyDisplay);
}

static void partySpeedInput(unsigned pressed) {
    if (!(pressed & (0x40u | 0x80u)))
        return;
    unsigned current = party.speedRequest
        ? party.speedRequest
        : party.self == party.host
            ? party.speed
            : party.speedRequests[party.self]
                ? party.speedRequests[party.self]
                : party.speed;
    unsigned speed = (pressed & 0x80u)
        ? (current < 10 ? current + 1 : 10)
        : (current > 1 ? current - 1 : 1);
    ta_vs_party_speed(&party, speed);
}

static void partyTouchSpeed(int y = 158);

static void partyResults(bool win, bool armed, const char* winnerName) {
    menuTouchEnabled = armed;
    accountFrame(
        win ? "GANASTE" : winnerName ? "LA PARTIDA TERMINO" : "REPITIENDO PARTIDA",
        !winnerName
            ? "EMPATES - SIN CAMBIO EN LA CALIFICACION"
            : party.ranked
                ? "CALIFICACION DE LA PARTIDA REGISTRADA"
                : "PARTIDA CASUAL - REVANCHA EN LA MISMA SALA"
    );
    ta_result_banner(screen, winnerName, 158, (uint32_t)GetTickCount());
    char text[80];
    snprintf(text, sizeof text, "VELOCIDAD %u  IZQ./DER. %s", party.speed, party.self == party.host ? "CAMBIAR" : "PEDIR");
    ta_vs_lan_text_box(screen, 96, 201, 320, 14, text, uiGold, 2);
    partyTouchSpeed(201);
    for (unsigned seat = 0; seat < 4; seat++) {
        if (party.members & (1u << seat)) {
            const char* status = !(party.present & (1u << seat))
                ? "DESCONECTADO"
                : party.ready & (1u << seat)
                    ? "QUIERE REVANCHA"
                    : "DECIDIENDO";
            snprintf(text, sizeof text, "%-8s %s%s", party.names[seat], status, seat == party.host ? " ANFITRION" : "");
            ta_menu_text(screen, 58, 224 + seat * 34, text, seat == party.self ? uiGold : uiText, 2);
            if (party.speedRequests[seat]) {
                snprintf(text, sizeof text, "PEDIR VELOCIDAD %u", party.speedRequests[seat]);
                ta_menu_text(screen, 170, 241 + seat * 34, text, uiMuted, 2);
            }
        }
    }
    ta_menu_text(screen, 44, 368, "TODOS LOS VOTOS PARA LA REVANCHA REGRESAN AL LOBBY", uiMuted, 2);
    accountFooter(
        armed ? (partyReplayPending ? "REPITIENDO  B DEJAR" : "A REVANCHA  B DEJAR") : "RESULTADOS - BOTONES BLOQUEADOS",
        party.waitingCount
            ? "NUEVO JUGADOR SE HA UNIDO - SIGUIENTE PARTIDA"
            : party.returning
                ? "ESPERANDO A OTROS JUGADORES"
                : "ELIGE LA VELOCIDAD Y LUEGO SOLICITA UNA REVANCHA"
    );
    menuTouchEnabled = true;
}

static int partyResultsConfirmTick(void) {
    int error = partyPump();
    return error ? error : party.phase != 3 ? 1 : 0;
}

static int partyPlay(void) {
    TA_Music_SetScene(TA_MUSIC_GAME);
    Snes* s = game.s;
    unsigned frame = 0, tick = 0, revision = 0, viewState = ~0u, viewTarget = ~0u;
    uint16_t previous = 0, previousGame = 0;
    bool lost = false, ended = false, inputArmed = false;
    uint32_t endedAt = 0;
    char winnerName[17] = {0};
    bool resultWin = false;
    const unsigned captureInterval = ta_party_capture_interval(ta_vs_party_count(party.members