// Any controller, button by button. SDL only reads a controller as a gamepad if it knows its layout, and for many (old
// DirectInput ones, cheap Bluetooth ones, arcade sticks) it does not, or guesses wrong. Here the player presses, one by
// one, what each of the Switch's buttons should be; that makes an ordinary SDL mapping, which SDL then applies to every
// controller of that kind, and from there on it is a controller like any other for the rest of the port.
// (the settings menu: Controls, Map a controller; kept in gamepad_mappings.txt beside mhgurecomp.ini)
// The file separates buttons with `;` and multiple inputs of one button with `,`: `leftshoulder:b9,b15;rightshoulder:b10`.
// It can hold several sets of mappings, each under a `[name]` line; the settings menu switches between them at once
// (padmap_scheme_use). Lines before any `[name]` are the "Default" set. A mapping made in the menu goes into the set in
// use. A file with no `[name]` lines works as before. A `# active: name` line at the top keeps the set in use by name,
// so the next start opens on it (by name, not index: a set taken out of the file shifts the others).
//
// SDL's own names are by position: "a" is the bottom face button, "b" the right one. The Switch's A is the right one,
// so A here goes to "b", and a mapped controller is always read by position (host_input.c: padmap_custom).
//
// It starts with the player moving every stick and trigger once and letting go: a trigger rests at one end of its axis
// but a controller reports that only from its first movement, and what rests where has to be known to tell a press.
#include "padmap.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

#define FILE_NAME "gamepad_mappings.txt"
#define WATCH_NS 1500000000ull  // the menu has not looked for this long: its pages were left
#define LIST_NS 500000000ull
#define PRESS 14000             // of 32768: an axis this far from rest
#define RELEASED 6000
#define MAX_AXES 32
#define MAX_HATS 8
#define MAX_BUTTONS 64
#define TRIGGER_REST 20000      // an axis resting beyond this runs from one end to the other, as a trigger's
#define INPUT_TEXT 16
#define GUID_TEXT 33            // (SDL_GUIDToString: 32 digits)
#define SCHEME_MAX PADMAP_SCHEMES        // the sets of mappings the file holds ([name] lines)
#define SCHEME_NAME PADMAP_SCHEME_NAME
#define ACTIVE_PREFIX "# active:"        // the set in use, a comment line at the top of the file

static const struct { const char *field, *title; } STEPS[] = {
    {"b", "A (right button: confirm, special attack)"},
    {"a", "B (bottom button: cancel, dodge)"},
    {"y", "X (top button: attack)"},
    {"x", "Y (left button: use item, sheathe)"},
    {"leftshoulder", "L (camera)"},
    {"rightshoulder", "R (guard, run)"},
    {"lefttrigger", "ZL"},
    {"righttrigger", "ZR"},
    {"start", "Plus (the game's menu)"},
    {"back", "Minus"},
    {"dpup", "D-pad up"},
    {"dpdown", "D-pad down"},
    {"dpleft", "D-pad left"},
    {"dpright", "D-pad right"},
    {"-lefty", "Left stick up"},
    {"+lefty", "Left stick down"},
    {"-leftx", "Left stick left"},
    {"+leftx", "Left stick right"},
    {"leftstick", "Left stick click"},
    {"-righty", "Right stick up"},
    {"+righty", "Right stick down"},
    {"-rightx", "Right stick left"},
    {"+rightx", "Right stick right"},
    {"rightstick", "Right stick click"},
};
#define STEP_COUNT ((int)(sizeof STEPS / sizeof *STEPS))

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint64_t watched;                      // padmap_watch's last call
    int count;                             // the list
    SDL_JoystickID ids[PADMAP_MAX];
    char names[PADMAP_MAX][64];
    bool custom[PADMAP_MAX];
    int begin, forget;                     // requests, index + 1
    bool cancel, save;
    bool active;                           // a controller is being mapped
    SDL_Joystick *joy;
    int step;
    bool held;                             // the last press has yet to be let go
    int naxes, nhats, nbuttons;
    Sint16 axis_rest[MAX_AXES];
    Uint8 hat_rest[MAX_HATS];
    char input[sizeof STEPS / sizeof *STEPS][INPUT_TEXT];
} P;
static char g_saved[PADMAP_MAX * 4][GUID_TEXT];  // those mapped by the player
static int g_nsaved;

// ---- the sets of mappings ([name] lines): the one in use, and switching between them (the menu's rows)
typedef struct { char guid[GUID_TEXT], line[1024]; } SchemeLine;
static struct {
    char name[SCHEME_NAME];
    SchemeLine *lines;
    int n, cap;
} g_schemes[SCHEME_MAX];
static int g_nschemes;
static int g_active;          // the set in use
static int g_switch = -1;     // a set asked for (index), applied in padmap_poll on SDL's thread
static int g_reload;          // the file was read again (a set taken out): apply the set in use anew
static int g_serial;          // each change of what SDL was given: host_input reopens its controllers

// ---- the file: one SDL mapping a line, the first field the controller's GUID
// Its fields are separated by `;`, and a comma inside a field gives that Switch button more inputs:
// `leftshoulder:b9,b15;rightshoulder:b10`. SDL only understands `field:input` pairs separated by commas, so that line
// is expanded to `leftshoulder:b9,leftshoulder:b15,rightshoulder:b10` before it reaches SDL. Old comma-only files work.
typedef struct {
    char *s;
    size_t n, cap;
} Buf;

static bool buf_add(Buf *b, const char *s, size_t n) {
    if (!b->s || b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 64;
        while (b->n + n + 1 > cap) cap *= 2;
        char *p = realloc(b->s, cap);
        if (!p) return false;
        b->s = p, b->cap = cap;
    }
    if (n) memcpy(b->s + b->n, s, n);
    b->n += n, b->s[b->n] = 0;
    return true;
}

static void trim_token(const char **s, size_t *n) {
    while (*n && (**s == ' ' || **s == '\t')) (*s)++, (*n)--;
    while (*n && ((*s)[*n - 1] == ' ' || (*s)[*n - 1] == '\t')) (*n)--;
}

static bool bare_input(const char *s, size_t n) {  // b9, a2~, +a0, -a1, h0.1: no control name before the input
    size_t i = 0;
    if (i < n && (s[i] == '+' || s[i] == '-')) i++;
    if (i >= n) return false;
    char kind = s[i++];
    if (kind != 'a' && kind != 'b' && kind != 'h') return false;
    if (i >= n || !isdigit((unsigned char)s[i])) return false;
    while (i < n && isdigit((unsigned char)s[i])) i++;
    if (kind == 'h') {
        if (i >= n || s[i] != '.') return false;
        i++;
        if (i >= n || !isdigit((unsigned char)s[i])) return false;
        while (i < n && isdigit((unsigned char)s[i])) i++;
    } else if (i < n && s[i] == '~') i++;
    return i == n;
}

// guid<sep>name<sep>out:in[,in...];out:in... -> SDL's comma form; <sep> is ',' or ';'
static char *mapping_expand(const char *line) {
    const char *p = line;
    Buf out = {0};
    for (int i = 0; i < 2; i++) {  // the GUID and the name: either separator, spaces allowed in the name
        const char *sep = strpbrk(p, ",;");
        if (!sep || !buf_add(&out, p, (size_t)(sep - p)) || !buf_add(&out, ",", 1)) {
            free(out.s);
            return NULL;
        }
        p = sep + 1;
    }
    char control[64] = "";
    size_t nc = 0;
    bool ok = true;
    while (*p) {
        const char *sep = strpbrk(p, ",;");  // ',' from an older file, ';' from the current one
        size_t n = sep ? (size_t)(sep - p) : strlen(p);
        const char *t = p;
        trim_token(&t, &n);
        if (n) {
            const char *colon = memchr(t, ':', n);
            if (colon) {
                const char *name = t;
                size_t fn = (size_t)(colon - t);
                trim_token(&name, &fn);
                if (fn < sizeof control) {
                    memcpy(control, name, fn);
                    control[fn] = 0, nc = fn;
                } else control[0] = 0, nc = 0;
                ok = buf_add(&out, t, n);
            } else if (nc && bare_input(t, n))
                ok = buf_add(&out, control, nc) && buf_add(&out, ":", 1) && buf_add(&out, t, n);
            else ok = buf_add(&out, t, n);
            if (!ok) break;
        }
        if (!sep) break;
        ok = buf_add(&out, ",", 1);  // SDL's field separator
        p = sep + 1;
    }
    if (ok) ok = buf_add(&out, "", 0);
    if (ok) return out.s;
    free(out.s);
    return NULL;
}

static bool guid_saved(const char *guid) {
    for (int i = 0; i < g_nsaved; i++)
        if (!strcmp(g_saved[i], guid)) return true;
    return false;
}

static void remember(const char *guid) {
    if (!guid_saved(guid) && g_nsaved < (int)(sizeof g_saved / sizeof *g_saved))
        snprintf(g_saved[g_nsaved++], GUID_TEXT, "%s", guid);
}

// a `[name]` line's name ("" not one); and the set of that name (-1 none)
static bool scheme_header(const char *l, char *name) {
    if (l[0] != '[') return false;
    const char *end = strchr(l, ']');
    if (!end) return false;
    const char *t = l + 1;
    size_t n = (size_t)(end - t);
    trim_token(&t, &n);
    if (!n || n >= SCHEME_NAME) return false;
    memcpy(name, t, n);
    name[n] = 0;
    return true;
}

static int scheme_find(const char *name) {
    for (int i = 0; i < g_nschemes; i++)
        if (!strcmp(g_schemes[i].name, name)) return i;
    return -1;
}

// the `# active: name` line's name ("" not one)
static bool active_line(const char *l, char *name) {
    const char *t = l;
    size_t n = strcspn(t, "\r\n");
    const size_t prefix = sizeof ACTIVE_PREFIX - 1;
    if (n < prefix || strncmp(t, ACTIVE_PREFIX, prefix)) return false;
    t += prefix, n -= prefix;
    trim_token(&t, &n);
    if (!n || n >= SCHEME_NAME) return false;
    memcpy(name, t, n);
    name[n] = 0;
    return true;
}

// a mapping line into scheme k of the memory (the file's own write is file_put's)
static void scheme_put(int k, const char *guid, const char *line) {
    for (int i = 0; i < g_schemes[k].n; i++)
        if (!strcmp(g_schemes[k].lines[i].guid, guid)) {
            if (line) snprintf(g_schemes[k].lines[i].line, 1024, "%s", line);
            else {
                g_schemes[k].lines[i] = g_schemes[k].lines[--g_schemes[k].n];
                if (!g_schemes[k].n) { free(g_schemes[k].lines), g_schemes[k].lines = NULL, g_schemes[k].cap = 0; }
            }
            return;
        }
    if (!line) return;
    if (g_schemes[k].n == g_schemes[k].cap) {
        int cap = g_schemes[k].cap ? g_schemes[k].cap * 2 : 4;
        SchemeLine *p = realloc(g_schemes[k].lines, (size_t)cap * sizeof *p);
        if (!p) return;
        g_schemes[k].lines = p, g_schemes[k].cap = cap;
    }
    SchemeLine *sl = &g_schemes[k].lines[g_schemes[k].n++];
    memcpy(sl->guid, guid, GUID_TEXT);
    snprintf(sl->line, 1024, "%s", line);
}

// file without the line of guid in scheme k, then `line` if any, under its [name]
static void file_put(int k, const char *guid, const char *line) {
    FILE *f = fopen(FILE_NAME, "r"), *o = fopen(FILE_NAME ".tmp", "w");
    if (!o) { LOG("[padmap] can't write %s\n", FILE_NAME); if (f) fclose(f); return; }
    int cur = 0;
    if (f) {
        char l[1024];
        size_t n = strlen(guid);
        while (fgets(l, sizeof l, f)) {
            char nm[SCHEME_NAME];
            if (scheme_header(l, nm)) {
                int j = scheme_find(nm);
                cur = j >= 0 ? j : -1;  // (a set the memory doesn't know: its lines pass through untouched)
            }
            if (!(cur == k && !strncmp(l, guid, n) && (l[n] == ',' || l[n] == ';'))) fputs(l, o);
        }
        fclose(f);
    }
    if (line) {
        if (k != cur) fprintf(o, "[%s]\n", g_schemes[k].name);
        fprintf(o, "%s\n", line);
    }
    fclose(o);
    remove(FILE_NAME);
    rename(FILE_NAME ".tmp", FILE_NAME);
}

// keep the set in use in the file: a comment line at the top, so the next start opens on it. It is a comment to the
// reader below, and SDL's own database readers ignore it too. Everything else is copied as it was.
static void active_save(const char *name) {
    FILE *f = fopen(FILE_NAME, "r"), *o = fopen(FILE_NAME ".tmp", "w");
    if (!o) { LOG("[padmap] can't write %s\n", FILE_NAME); if (f) fclose(f); return; }
    fprintf(o, "%s %s\n", ACTIVE_PREFIX, name);
    if (f) {
        char l[1024];
        while (fgets(l, sizeof l, f)) {
            char nm[SCHEME_NAME];
            if (!active_line(l, nm)) fputs(l, o);
        }
        fclose(f);
    }
    fclose(o);
    remove(FILE_NAME);
    rename(FILE_NAME ".tmp", FILE_NAME);
}

// the file into g_schemes (SDL is given nothing here). Lines before any [name] are the "Default" set; a file with no
// [name] lines is that set alone, as before. A line SDL cannot read is kept in its set all the same, so writing the
// file back never loses it; only giving it to SDL is skipped.
static void schemes_read(void) {
    for (int i = 0; i < g_nschemes; i++) free(g_schemes[i].lines);
    memset(g_schemes, 0, sizeof g_schemes);
    g_nschemes = 0;
    g_active = 0;
    char active_name[SCHEME_NAME] = "";
    FILE *f = fopen(FILE_NAME, "r");
    if (!f) return;
    char l[1024];
    int cur = -1;
    while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\r\n")] = 0;
        const char *t = l;
        size_t n = strlen(t);
        trim_token(&t, &n);
        if (active_line(l, active_name)) continue;  // (the set to open on; resolved after all the [name] lines)
        if (!n || t[0] == '#' || t[0] == ';') continue;  // (a comment: SDL's own database files have them)
        if (l[0] == '[') {
            char nm[SCHEME_NAME];
            if (!scheme_header(l, nm)) continue;
            cur = scheme_find(nm);
            if (cur < 0) {
                if (g_nschemes == SCHEME_MAX) { cur = -1; continue; }
                cur = g_nschemes++;
                snprintf(g_schemes[cur].name, SCHEME_NAME, "%s", nm);
            }
            continue;
        }
        if (cur < 0) {
            if (!g_nschemes) snprintf(g_schemes[g_nschemes++].name, SCHEME_NAME, "Default");
            cur = 0;
        }
        char guid[GUID_TEXT] = "";
        const char *sep = strpbrk(t, ",;");
        if (sep && (size_t)(sep - t) < GUID_TEXT) {
            memcpy(guid, t, (size_t)(sep - t));
            guid[sep - t] = 0;
        }
        if (!guid[0]) continue;
        char line[1024];
        snprintf(line, sizeof line, "%.*s", (int)n, t);
        scheme_put(cur, guid, line);
    }
    fclose(f);
    if (active_name[0]) {
        int k = scheme_find(active_name);
        if (k >= 0) g_active = k;  // (a name no longer in the file: open on the first set)
    }
}

// A GUID the set in use doesn't map goes back to what SDL makes of it: SDL_SetGamepadMapping(id, NULL) puts an empty
// API-priority mapping ("*,*,") over SDL's own database entry, so a controller of that kind is no gamepad until mapped
// again - which is what Forget promises. A connected one is found by its GUID; an unplugged one keeps that empty
// mapping until the game starts again (as Forget always said: the next start reads it as before).
static void mapping_forget(const char *guid_text) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetJoysticks(&n);
    for (int i = 0; i < n; i++) {
        char guid[GUID_TEXT];
        SDL_GUIDToString(SDL_GetJoystickGUIDForID(ids[i]), guid, sizeof guid);
        if (!strcmp(guid, guid_text)) { SDL_SetGamepadMapping(ids[i], NULL); break; }
    }
    SDL_free(ids);
}

// scheme k's lines to SDL, over what it was given before: a mapping replaces one of the same GUID (both are
// API-priority, so the later wins), and a GUID the set doesn't have is forgotten. g_saved follows, so padmap_custom
// answers for the set in use alone.
static void scheme_apply(int k, bool persist) {
    if (k < 0 || k >= g_nschemes) k = 0;
    for (int i = 0; i < g_nsaved; i++) {
        bool kept = false;
        for (int j = 0; j < g_schemes[k].n && !kept; j++)
            kept = !strcmp(g_schemes[k].lines[j].guid, g_saved[i]);
        if (!kept) mapping_forget(g_saved[i]);
    }
    g_nsaved = 0;
    int n = 0;
    for (int i = 0; i < g_schemes[k].n; i++) {
        char *mapping = mapping_expand(g_schemes[k].lines[i].line);
        if (!mapping) continue;
        int added = SDL_AddGamepadMapping(mapping);
        if (added >= 0) remember(mapping), n++;  // (the expanded form starts with "guid,name,")
        free(mapping);
    }
    g_active = k;
    if (persist) active_save(g_schemes[k].name);  // (the choice outlives this run; not at startup: nothing changed)
    g_serial++;
    LOG("[padmap] scheme \"%s\": %d mapped controller(s)\n", g_schemes[k].name, n);
}

void padmap_init(void) {
    schemes_read();
    if (!g_nschemes) snprintf(g_schemes[g_nschemes++].name, SCHEME_NAME, "Default");  // (a mapping made has somewhere to go)
    scheme_apply(g_active, false);
}

bool padmap_custom(SDL_JoystickID id) {
    char guid[GUID_TEXT];
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), guid, sizeof guid);
    return guid_saved(guid);
}

// ---- reading it
static void snapshot(void) {
    for (int i = 0; i < P.naxes; i++) P.axis_rest[i] = SDL_GetJoystickAxis(P.joy, i);
    for (int i = 0; i < P.nhats; i++) P.hat_rest[i] = SDL_GetJoystickHat(P.joy, i);
}

static bool all_released(void) {
    for (int i = 0; i < P.nbuttons; i++)
        if (SDL_GetJoystickButton(P.joy, i)) return false;
    for (int i = 0; i < P.nhats; i++)
        if (SDL_GetJoystickHat(P.joy, i) != P.hat_rest[i]) return false;
    for (int i = 0; i < P.naxes; i++)
        if (abs(SDL_GetJoystickAxis(P.joy, i) - P.axis_rest[i]) > RELEASED) return false;
    return true;
}

static bool is_trigger(int step) { return !strcmp(STEPS[step].field, "lefttrigger") || !strcmp(STEPS[step].field, "righttrigger"); }

// what is pressed now, in a mapping's terms: b3, h0.1, +a2... (the strongest axis, if nothing else); false: nothing
static bool read_input(int step, char *out) {
    for (int i = 0; i < P.nbuttons; i++)
        if (SDL_GetJoystickButton(P.joy, i)) { snprintf(out, INPUT_TEXT, "b%d", i); return true; }
    for (int i = 0; i < P.nhats; i++) {
        Uint8 v = SDL_GetJoystickHat(P.joy, i) & ~P.hat_rest[i];
        static const Uint8 dirs[4] = {SDL_HAT_UP, SDL_HAT_RIGHT, SDL_HAT_DOWN, SDL_HAT_LEFT};
        for (int d = 0; d < 4; d++)
            if (v & dirs[d]) { snprintf(out, INPUT_TEXT, "h%d.%d", i, dirs[d]); return true; }
    }
    int best = -1, far = PRESS;
    for (int i = 0; i < P.naxes; i++) {
        int d = abs(SDL_GetJoystickAxis(P.joy, i) - P.axis_rest[i]);
        if (d > far) far = d, best = i;
    }
    if (best < 0) return false;
    int rest = P.axis_rest[best], now = SDL_GetJoystickAxis(P.joy, best);
    if (is_trigger(step) && rest < -TRIGGER_REST) snprintf(out, INPUT_TEXT, "a%d", best);
    else if (is_trigger(step) && rest > TRIGGER_REST) snprintf(out, INPUT_TEXT, "a%d~", best);
    else snprintf(out, INPUT_TEXT, "%ca%d", now > rest ? '+' : '-', best);
    return true;
}

static bool used(const char *input, int upto) {  // (a press already taken: a noisy axis, a double press)
    for (int i = 0; i < upto; i++)
        if (!strcmp(P.input[i], input)) return true;
    return false;
}

static void stop(void) {
    if (P.joy) SDL_CloseJoystick(P.joy);
    P.joy = NULL, P.active = false, P.held = false;
    P.cancel = P.save = false;
}

static void apply(void) {
    char guid[GUID_TEXT], name[64], line[1024];
    SDL_GUIDToString(SDL_GetJoystickGUID(P.joy), guid, sizeof guid);
    snprintf(name, sizeof name, "%s", SDL_GetJoystickName(P.joy) ? SDL_GetJoystickName(P.joy) : "Controller");
    for (char *c = name; *c; c++)
        if (*c == ',' || *c == '\r' || *c == '\n') *c = ' ';
    int n = snprintf(line, sizeof line, "%s,%s,", guid, name);
    for (int i = 0; i < STEP_COUNT; i++)
        if (P.input[i][0]) n += snprintf(line + n, sizeof line - (size_t)n, "%s:%s;", STEPS[i].field, P.input[i]);
    n += snprintf(line + n, sizeof line - (size_t)n, "platform:%s;", SDL_GetPlatform());
    char *mapping = mapping_expand(line);  // the file's `;` form, as SDL's comma-separated mapping
    int r = mapping ? SDL_AddGamepadMapping(mapping) : -1;
    free(mapping);
    LOG("[padmap] %s: %s (%s)\n", name, line, r < 0 ? SDL_GetError() : "in use");
    if (r < 0) return;
    file_put(g_active, guid, line);
    scheme_put(g_active, guid, line);
    remember(guid);
    g_serial++;
}

static void refresh_list(void) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetJoysticks(&n);
    P.count = 0;
    for (int i = 0; i < n && P.count < PADMAP_MAX; i++) {
        const char *name = SDL_GetJoystickNameForID(ids[i]);
        // (not controllers, though Android lists them: runtime/host_input.c says the same of gamepads)
        static const char *const not_pads[] = {"qwerty", "virtual", "gpio", "keypad", "consumer control"};
        bool skip = false;
        for (unsigned k = 0; name && k < sizeof not_pads / sizeof *not_pads; k++)
            skip |= SDL_strcasestr(name, not_pads[k]) != NULL;
        if (skip) continue;
        P.ids[P.count] = ids[i];
        snprintf(P.names[P.count], 64, "%s", name ? name : "?");
        P.custom[P.count++] = padmap_custom(ids[i]);
    }
    SDL_free(ids);
}

void padmap_poll(void) {
    static uint64_t next_list;
    pthread_mutex_lock(&g_mu);
    uint64_t now = plat_now_ns();
    bool watched = P.watched && now - P.watched < WATCH_NS;
    if (watched && now >= next_list) refresh_list(), next_list = now + LIST_NS;
    if (g_switch >= 0) {  // (another set of mappings asked for: the menu's rows)
        int k = g_switch;
        g_switch = -1;
        if (P.joy) stop();  // (its mapping's buttons would be the other set's)
        if (k != g_active) scheme_apply(k, true);
        next_list = 0;
    }
    if (g_reload) {  // (the file was read again: a set taken out)
        g_reload = 0;
        if (P.joy) stop();
        scheme_apply(g_active, true);
        next_list = 0;
    }
    if (P.forget) {
        int i = P.forget - 1;
        P.forget = 0;
        if (i < P.count) {
            char guid[GUID_TEXT];
            SDL_GUIDToString(SDL_GetJoystickGUIDForID(P.ids[i]), guid, sizeof guid);
            file_put(g_active, guid, NULL);
            scheme_put(g_active, guid, NULL);
            mapping_forget(guid);
            for (int k = 0; k < g_nsaved; k++)
                if (!strcmp(g_saved[k], guid)) memcpy(g_saved[k], g_saved[--g_nsaved], GUID_TEXT);
            g_serial++;
            next_list = 0;
        }
    }
    if (P.begin) {
        int i = P.begin - 1;
        P.begin = 0;
        if (P.joy) stop();
        SDL_Joystick *j = i < P.count ? SDL_OpenJoystick(P.ids[i]) : NULL;
        if (j) {
            P.joy = j, P.active = true, P.step = PADMAP_REST, P.held = false;
            P.naxes = SDL_clamp(SDL_GetNumJoystickAxes(j), 0, MAX_AXES);
            P.nhats = SDL_clamp(SDL_GetNumJoystickHats(j), 0, MAX_HATS);
            P.nbuttons = SDL_clamp(SDL_GetNumJoystickButtons(j), 0, MAX_BUTTONS);
            memset(P.input, 0, sizeof P.input);
            LOG("[padmap] mapping %s: %d axes, %d hats, %d buttons\n", P.names[i], P.naxes, P.nhats, P.nbuttons);
        } else {
            P.active = false;
        }
    }
    if (P.joy && (P.cancel || !watched || !SDL_JoystickConnected(P.joy))) {
        LOG("[padmap] stopped: %s\n", P.cancel ? "cancelled" : !watched ? "the menu left" : "the controller is gone");
        stop();
    } else if (P.joy && P.save) {
        apply();
        stop();
        next_list = 0;
    }
    if (P.joy && P.step >= 0 && P.step < STEP_COUNT) {
        if (P.held) {
            if (all_released()) P.held = false;
        } else {
            char in[INPUT_TEXT];
            if (read_input(P.step, in)) {
                if (!used(in, P.step)) {
                    LOG("[padmap] %s: %s\n", STEPS[P.step].field, in);
                    memcpy(P.input[P.step++], in, INPUT_TEXT);
                }
                P.held = true;
            }
        }
    }
    pthread_mutex_unlock(&g_mu);
}

// ---- the settings menu's
void padmap_watch(void) {
    pthread_mutex_lock(&g_mu);
    P.watched = plat_now_ns();
    pthread_mutex_unlock(&g_mu);
}

bool padmap_active(void) {
    pthread_mutex_lock(&g_mu);
    bool a = P.active;
    pthread_mutex_unlock(&g_mu);
    return a;
}

int padmap_list(char names[][64], bool *custom, int max) {
    pthread_mutex_lock(&g_mu);
    int n = P.count < max ? P.count : max;
    for (int i = 0; i < n; i++) {
        memcpy(names[i], P.names[i], 64);
        custom[i] = P.custom[i];
    }
    pthread_mutex_unlock(&g_mu);
    return n;
}

void padmap_begin(int index) {
    pthread_mutex_lock(&g_mu);
    P.begin = index + 1, P.watched = plat_now_ns();
    P.active = true, P.step = PADMAP_REST;  // (it opens on the main thread)
    pthread_mutex_unlock(&g_mu);
}

int padmap_step(void) {
    pthread_mutex_lock(&g_mu);
    int s = P.step;
    pthread_mutex_unlock(&g_mu);
    return s;
}

int padmap_steps(void) { return STEP_COUNT; }
const char *padmap_step_title(int step) { return step >= 0 && step < STEP_COUNT ? STEPS[step].title : ""; }

void padmap_continue(void) {
    pthread_mutex_lock(&g_mu);
    if (P.joy && P.step == PADMAP_REST) snapshot(), P.step = 0, P.held = false;
    pthread_mutex_unlock(&g_mu);
}

void padmap_skip(void) {
    pthread_mutex_lock(&g_mu);
    if (P.joy && P.step >= 0 && P.step < STEP_COUNT) P.input[P.step++][0] = 0, P.held = false;
    pthread_mutex_unlock(&g_mu);
}

void padmap_back(void) {
    pthread_mutex_lock(&g_mu);
    if (P.joy && P.step > 0) P.input[--P.step][0] = 0, P.held = true;
    pthread_mutex_unlock(&g_mu);
}

void padmap_save(void) {
    pthread_mutex_lock(&g_mu);
    P.save = true;
    pthread_mutex_unlock(&g_mu);
}

void padmap_cancel(void) {
    pthread_mutex_lock(&g_mu);
    P.cancel = true;
    pthread_mutex_unlock(&g_mu);
}

void padmap_forget(int index) {
    pthread_mutex_lock(&g_mu);
    P.forget = index + 1;
    pthread_mutex_unlock(&g_mu);
}

// ---- the sets of mappings, for the menu's rows
int padmap_schemes(char names[][SCHEME_NAME], int max) {
    pthread_mutex_lock(&g_mu);
    int n = g_nschemes < max ? g_nschemes : max;
    for (int i = 0; i < n; i++) memcpy(names[i], g_schemes[i].name, SCHEME_NAME);
    pthread_mutex_unlock(&g_mu);
    return n;
}

int padmap_scheme_active(void) {
    pthread_mutex_lock(&g_mu);
    int k = g_active;
    pthread_mutex_unlock(&g_mu);
    return k;
}

void padmap_scheme_use(int index) {
    pthread_mutex_lock(&g_mu);
    if (index >= 0 && index < g_nschemes) g_switch = index;
    pthread_mutex_unlock(&g_mu);
}

int padmap_serial(void) {
    pthread_mutex_lock(&g_mu);
    int s = g_serial;
    pthread_mutex_unlock(&g_mu);
    return s;
}

bool padmap_scheme_new(const char *name) {
    pthread_mutex_lock(&g_mu);
    bool ok = false;
    char clean[SCHEME_NAME];
    if (name && g_nschemes < SCHEME_MAX) {
        size_t n = 0;  // (no [ ] or line breaks: the file's own [name] lines)
        for (const char *c = name; *c && n < SCHEME_NAME - 1; c++)
            if (*c != '[' && *c != ']' && *c != '\r' && *c != '\n') clean[n++] = *c;
        clean[n] = 0;
        const char *t = clean;
        trim_token(&t, &n);
        if (n && scheme_find(t) < 0) {
            FILE *f = fopen(FILE_NAME, "a");
            if (f) {
                fprintf(f, "[%s]\n", t);
                fclose(f);
                snprintf(g_schemes[g_nschemes].name, SCHEME_NAME, "%s", t);
                g_switch = g_nschemes++;  // (the new set is the one in use, empty until a controller is mapped)
                ok = true;
            } else LOG("[padmap] can't write %s\n", FILE_NAME);
        }
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}

void padmap_scheme_drop(int index) {
    pthread_mutex_lock(&g_mu);
    if (index > 0 && index < g_nschemes) {  // ("Default", the first, stays: a file with no [name] lines is it)
        FILE *f = fopen(FILE_NAME, "r"), *o = fopen(FILE_NAME ".tmp", "w");
        if (o) {
            if (f) {
                char l[1024];
                bool in = false;
                while (fgets(l, sizeof l, f)) {
                    char nm[SCHEME_NAME];
                    if (scheme_header(l, nm)) in = !strcmp(nm, g_schemes[index].name);
                    if (!in) fputs(l, o);
                }
                fclose(f);
            }
            fclose(o);
            remove(FILE_NAME);
            rename(FILE_NAME ".tmp", FILE_NAME);
            free(g_schemes[index].lines);
            if (g_switch == index) g_switch = -1;
            else if (g_switch == g_nschemes - 1) g_switch = index;  // (the last swaps into its place)
            if (g_active == index) g_active = 0;
            else if (g_active == g_nschemes - 1) g_active = index;
            g_schemes[index] = g_schemes[--g_nschemes];
            memset(&g_schemes[g_nschemes], 0, sizeof g_schemes[g_nschemes]);
            g_reload = 1;  // (the set in use is applied anew in padmap_poll, on SDL's thread)
        } else {
            LOG("[padmap] can't write %s\n", FILE_NAME);
            if (f) fclose(f);
        }
    }
    pthread_mutex_unlock(&g_mu);
}
