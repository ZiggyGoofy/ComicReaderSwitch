#include <switch.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <SDL2/SDL_image.h>

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <dirent.h>

#include "file_browser.h"
#include "archive.h"
#include "progress.h"
#include "thumbnail.h"
#include "strings.h"
#include "config.h"
#include "pins.h"

#define SCREEN_W 1280
#define SCREEN_H 720

#define ZOOM_MIN 1.0f
#define ZOOM_MAX 4.0f
// En mode défilement, dézoomer en dessous de 1x a du sens (voir plus de
// contenu à la fois), contrairement au mode page où 1x est déjà la limite
// "page entière visible" calculée dynamiquement.
#define STRIP_ZOOM_MIN 0.3f
#define ZOOM_SPEED_PER_FRAME 0.02f
#define PAN_SPEED_PER_FRAME 14.0f

// Vitesse du stick gauche (déplacement / défilement) : multiplicateurs réglables
// dans les réglages ; l'indice 2 (x1.00) correspond à la vitesse d'origine.
#define SCROLL_SPEED_LEVELS 6
static const float k_scroll_speed_mult[SCROLL_SPEED_LEVELS] = { 0.5f, 0.75f, 1.0f, 1.5f, 2.0f, 3.0f };
static int g_scroll_speed = 2;
#define PAN_SPEED (PAN_SPEED_PER_FRAME * k_scroll_speed_mult[g_scroll_speed])
#define STICK_DEADZONE 8000

#define BAR_MARGIN 40
#define BAR_OVERLAY_H 110
#define BAR_TOP_Y(rh) ((rh) - BAR_OVERLAY_H)
#define BAR_TRACK_Y(rh) ((rh) - 38)
#define BAR_TRACK_H 16
#define BAR_THUMB_R 22

#define MODE_BUTTON_X (BAR_MARGIN + 200)
#define MODE_BUTTON_Y(rh) (BAR_TOP_Y(rh) + 6)
#define MODE_BUTTON_W 260
#define MODE_BUTTON_H 28

// --- Canevas portrait utilisé quand la lecture est tournée à 90° ---
#define CANVAS_W SCREEN_H  // 720 : largeur du canevas portrait
#define CANVAS_H SCREEN_W  // 1280 : hauteur du canevas portrait

#define SWIPE_THRESHOLD_PX 80
#define PINCH_ZOOM_SCALE 0.006f

#define SIDEBAR_W 260

#define CONTENT_MARGIN 32
#define GRID_COLS 4
#define GRID_GAP 14
#define GRID_TOP 36
#define GRID_FOOTER_H 40
#define GRID_TILE_W ((SCREEN_W - SIDEBAR_W - 2 * CONTENT_MARGIN - (GRID_COLS - 1) * GRID_GAP) / GRID_COLS)
#define GRID_COVER_H ((int)(GRID_TILE_W * 1.1f))
#define GRID_TITLE_H 22
#define GRID_COUNTER_H 26 // ligne du compteur, sous le titre
#define GRID_ROW_H (GRID_COVER_H + 8 + GRID_TITLE_H + GRID_COUNTER_H + GRID_GAP)

#define DETAIL_MARGIN 40
#define DETAIL_HEADER_H 70
#define DETAIL_FOOTER_H 40
#define HERO_COVER_W 260
#define HERO_COVER_H 380
#define DETAIL_LIST_GAP 40
#define DETAIL_ROW_H 46

typedef enum {
    APP_STATE_BROWSER,
    APP_STATE_READER,
    APP_STATE_SETTINGS,
    APP_STATE_CONTROLS
} AppState;

typedef enum {
    READ_MODE_PAGE,
    READ_MODE_STRIP
} ReadMode;

#define STRIP_BEFORE 1
#define STRIP_AFTER 3
#define STRIP_WINDOW (STRIP_BEFORE + 1 + STRIP_AFTER)
#define STRIP_CENTER STRIP_BEFORE
// Page décodée, découpée en tuiles si elle dépasse la taille maximale de
// texture du GPU (voir pagetex_from_surface plus bas).
#define PAGETEX_MAX_TILES 8
typedef struct {
    SDL_Texture *tiles[PAGETEX_MAX_TILES];
    int tile_h[PAGETEX_MAX_TILES];
    int n;
    int w, h; // taille de l'image entière, en pixels
} PageTex;

typedef struct {
    int page_index;
    PageTex *tex;
    int draw_h;
} StripSlot;

static TTF_Font *g_font = NULL;
static TTF_Font *g_font_title = NULL;
static PlFontData g_font_data;

static const UIStrings *UI = NULL;

// Petit message d'erreur temporaire affiché à l'écran (dossier/bibliothèque),
// pour les échecs qui seraient sinon invisibles (ex: archive impossible à
// ouvrir). Se dessine par-dessus l'écran courant pendant quelques secondes.
#define ERROR_MSG_DURATION_FRAMES 240 // ~4 secondes à 60 fps
static char g_error_message[160] = "";
static int g_error_frames_left = 0;

static void show_error_message(const char *msg) {
    strncpy(g_error_message, msg, sizeof(g_error_message) - 1);
    g_error_message[sizeof(g_error_message) - 1] = '\0';
    g_error_frames_left = ERROR_MSG_DURATION_FRAMES;
}

static char g_entry_labels[FB_MAX_ENTRIES][40];
// Compteur "lus/total" affiché sous chaque œuvre de la bibliothèque.
static char g_entry_counts[FB_MAX_ENTRIES][16];
static bool g_entry_all_read[FB_MAX_ENTRIES];
static bool g_entry_count_ready[FB_MAX_ENTRIES];

// Cache des comptages par nom d'œuvre : évite de relire la progression de
// tous les chapitres à chaque retour à la bibliothèque.
typedef struct {
    char name[FB_MAX_NAME];
    int read_count;
    int total_count;
    bool valid;
    bool verified; // recompté pendant cette session (sinon : valeur lue sur la SD)
} CountCacheEntry;
static CountCacheEntry g_count_cache[FB_MAX_ENTRIES];

// Recherche par titre (vide = pas de filtre) et filtre chaud (0 = désactivé).
static char g_search_query[64] = "";

// Doubles pages : une page plus large que haute est ajustée à l'écran à son
// affichage, et pivotée de 90° en mode portrait pour occuper toute la longueur
// de l'écran (on tourne alors la console, comme en paysage).
static bool g_page_rotated = false;   // page courante pivotée de 90° (sens horaire)
static bool g_view_portrait = false;  // mode portrait actif
static bool g_double_auto = true;     // réglage : pivoter automatiquement
static bool g_fit_pending = false;    // ajuster le zoom à la page avant le prochain rendu
#define WARM_LEVELS 5
static int g_warm_level = 0;
static SDL_Texture *g_thumb_textures[FB_MAX_ENTRIES];

static SDL_Texture *g_hero_thumb = NULL;
static int g_hero_thumb_index = -1;

static void save_current_progress(const ComicArchive *ar);

static bool load_system_font(void) {
    Result rc = plGetSharedFontByType(&g_font_data, PlSharedFontType_Standard);
    if (R_FAILED(rc)) {
        printf("plGetSharedFontByType a échoué: 0x%x\n", rc);
        return false;
    }

    SDL_RWops *rw1 = SDL_RWFromConstMem(g_font_data.address, (int)g_font_data.size);
    if (rw1) g_font = TTF_OpenFontRW(rw1, 1, 22);

    SDL_RWops *rw2 = SDL_RWFromConstMem(g_font_data.address, (int)g_font_data.size);
    if (rw2) g_font_title = TTF_OpenFontRW(rw2, 1, 34);

    return g_font != NULL;
}

static uint64_t fnv_hash(const char *str, uint64_t seed);

// Mesure d'un texte, mémorisée : TTF_SizeUTF8 est coûteux et on l'appelait des
// dizaines de fois par image (troncature des titres, centrage...).
#define WIDTH_CACHE_SIZE 1024
typedef struct { uint64_t key; int w; bool valid; } WidthSlot;
static WidthSlot g_width_cache[WIDTH_CACHE_SIZE];

static int text_width_ex(TTF_Font *font, const char *text) {
    if (!font || !text || !text[0]) return 0;

    uint64_t key = fnv_hash(text, (uint64_t)(uintptr_t)font);
    WidthSlot *slot = &g_width_cache[key % WIDTH_CACHE_SIZE];
    if (slot->valid && slot->key == key) return slot->w;

    int w = 0, h = 0;
    if (TTF_SizeUTF8(font, text, &w, &h) != 0) return 0;
    slot->key = key;
    slot->w = w;
    slot->valid = true;
    return w;
}

static int text_width(const char *text) {
    return text_width_ex(g_font, text);
}

// --- Cache de miniatures -------------------------------------------------
// Les textures survivent aux changements de dossier : revenir à la
// bibliothèque ne redécode plus aucune image. Éviction LRU quand le cache est
// plein ; les échecs (pas de couverture) sont mémorisés eux aussi.
#define THUMB_CACHE_SIZE 80
typedef struct {
    uint64_t key;
    SDL_Texture *tex;
    unsigned long last_used;
    bool valid;
} ThumbSlot;
static ThumbSlot g_thumb_cache[THUMB_CACHE_SIZE];
static unsigned long g_thumb_tick = 0;

// Cache du comic "représentatif" d'un dossier (évite de re-parcourir
// l'arborescence sur la SD à chaque affichage).
#define REP_CACHE_SIZE 256
typedef struct {
    uint64_t key;
    char path[FB_MAX_PATH];
    bool found;
    bool valid;
} RepSlot;
static RepSlot g_rep_cache[REP_CACHE_SIZE];
static int g_rep_next = 0;

// Budget de chargements par image : un chargement qui manque dans le cache
// (décodage d'un PNG, génération d'une miniature, comptage des chapitres...)
// peut durer plusieurs dizaines de ms. Au lieu de tous les faire d'un coup
// pendant une image (saccade), on en fait un par image ; en attendant, la
// case affiche son emplacement vide et se remplit à l'image suivante.
#define FRAME_THUMB_LOAD_BUDGET 1
#define FRAME_COUNT_LOAD_BUDGET 1
static int g_frame_thumb_loads = 0;
static int g_frame_count_loads = 0;

static uint64_t fnv_hash(const char *str, uint64_t seed) {
    uint64_t h = 1469598103934665603ULL ^ seed;
    for (; *str; str++) {
        h ^= (unsigned char)*str;
        h *= 1099511628211ULL;
    }
    return h;
}

static bool find_representative_cached(const char *dir_path, char *out, size_t out_size) {
    uint64_t key = fnv_hash(dir_path, 0);
    for (int i = 0; i < REP_CACHE_SIZE; i++) {
        if (g_rep_cache[i].valid && g_rep_cache[i].key == key) {
            if (!g_rep_cache[i].found) return false;
            snprintf(out, out_size, "%s", g_rep_cache[i].path);
            return true;
        }
    }

    RepSlot *slot = &g_rep_cache[g_rep_next];
    g_rep_next = (g_rep_next + 1) % REP_CACHE_SIZE;
    slot->key = key;
    slot->valid = true;
    slot->found = fb_find_representative_comic(dir_path, slot->path, sizeof(slot->path), 6);
    if (!slot->found) return false;
    snprintf(out, out_size, "%s", slot->path);
    return true;
}

static SDL_Texture *thumb_cache_get(SDL_Renderer *renderer, const char *full_path, bool is_dir,
                                     int w, int h) {
    uint64_t key = fnv_hash(full_path, ((uint64_t)w << 32) | (uint64_t)h);

    int victim = -1;
    unsigned long oldest = (unsigned long)-1;
    for (int i = 0; i < THUMB_CACHE_SIZE; i++) {
        if (g_thumb_cache[i].valid) {
            if (g_thumb_cache[i].key == key) {
                g_thumb_cache[i].last_used = ++g_thumb_tick;
                return g_thumb_cache[i].tex;
            }
            if (g_thumb_cache[i].last_used < oldest) {
                oldest = g_thumb_cache[i].last_used;
                victim = i;
            }
        } else if (victim < 0 || g_thumb_cache[victim].valid) {
            victim = i;
        }
    }

    if (g_frame_thumb_loads >= FRAME_THUMB_LOAD_BUDGET) return NULL; // pas encore chargé : réessaiera à l'image suivante
    g_frame_thumb_loads++;

    SDL_Texture *tex = NULL;
    if (is_dir) {
        char representative[FB_MAX_PATH];
        if (find_representative_cached(full_path, representative, sizeof(representative))) {
            tex = thumbnail_get(renderer, full_path, representative, w, h);
        }
    } else {
        tex = thumbnail_get(renderer, full_path, full_path, w, h);
    }

    if (victim >= 0) {
        if (g_thumb_cache[victim].valid && g_thumb_cache[victim].tex) {
            SDL_DestroyTexture(g_thumb_cache[victim].tex);
        }
        g_thumb_cache[victim].key = key;
        g_thumb_cache[victim].tex = tex;
        g_thumb_cache[victim].last_used = ++g_thumb_tick;
        g_thumb_cache[victim].valid = true;
    }
    return tex;
}

// Oublie les références aux miniatures de l'écran courant (sans détruire les
// textures, qui restent dans le cache).
static void reset_thumbnail_refs(void) {
    for (int i = 0; i < FB_MAX_ENTRIES; i++) {
        g_thumb_textures[i] = NULL;
    }
    g_hero_thumb = NULL;
    g_hero_thumb_index = -1;
}

// Vide tout (changement de dossier de comics, fermeture de l'appli).
static void clear_thumbnail_cache(void) {
    reset_thumbnail_refs();
    for (int i = 0; i < THUMB_CACHE_SIZE; i++) {
        if (g_thumb_cache[i].valid && g_thumb_cache[i].tex) {
            SDL_DestroyTexture(g_thumb_cache[i].tex);
        }
        g_thumb_cache[i].valid = false;
        g_thumb_cache[i].tex = NULL;
    }
    for (int i = 0; i < REP_CACHE_SIZE; i++) g_rep_cache[i].valid = false;
}

// Compte récursivement (profondeur limitée) les chapitres d'une œuvre et
// ceux déjà lus.
static void count_series(const char *dir_path, int depth, int *read_count, int *total_count) {
    if (depth <= 0) return;
    DIR *dir = opendir(dir_path);
    if (!dir) return;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;

        char path[FB_MAX_PATH];
        int written = snprintf(path, sizeof(path), "%s/%s", dir_path, ent->d_name);
        if (written <= 0 || (size_t)written >= sizeof(path)) continue;

        if (ent->d_type == DT_DIR) {
            count_series(path, depth - 1, read_count, total_count);
        } else if (fb_is_comic_file(ent->d_name)) {
            (*total_count)++;
            int page, total;
            if (progress_load(path, &page, &total) && total > 0 && page >= total - 1) {
                (*read_count)++;
            }
        }
    }
    closedir(dir);
}

static void refresh_entry_labels(const FileBrowser *fb) {
    bool at_root = fb_is_at_root(fb);
    for (int i = 0; i < fb->entry_count; i++) {
        g_entry_labels[i][0] = '\0';
        g_entry_counts[i][0] = '\0';
        g_entry_all_read[i] = false;
        g_entry_count_ready[i] = !at_root; // calculé à la demande (voir ensure_count_loaded)
        if (fb->entries[i].is_dir) continue;

        char full_path[FB_MAX_PATH];
        int written = snprintf(full_path, sizeof(full_path), "%s/%s",
                                fb->base_path, fb->entries[i].name);
        if (written <= 0 || (size_t)written >= sizeof(full_path)) continue;

        int page, total;
        if (!progress_load(full_path, &page, &total) || total <= 0) continue;

        if (page >= total - 1) {
            snprintf(g_entry_labels[i], sizeof(g_entry_labels[i]), "%s", UI->progress_done);
        } else {
            snprintf(g_entry_labels[i], sizeof(g_entry_labels[i]),
                     UI->progress_in_progress_fmt, page + 1, total);
        }
    }
}

static void invalidate_count_cache(const char *name) {
    for (int i = 0; i < FB_MAX_ENTRIES; i++) {
        if (g_count_cache[i].valid && (name == NULL || strcmp(g_count_cache[i].name, name) == 0)) {
            g_count_cache[i].valid = false;
        }
    }
}

// --- Compteurs sauvegardés sur la SD -------------------------------------
// Les "lus/total" sont écrits dans counts.txt et rechargés au lancement : ils
// s'affichent donc immédiatement. Ils sont ensuite revérifiés (recomptés) en
// arrière-plan pour les œuvres affichées, au cas où un chapitre aurait été
// ajouté, supprimé ou lu entre-temps. Ce fichier ne contient que ces totaux :
// la progression de lecture elle-même est dans le dossier progress/.
#define COUNTS_PATH "/switch/ComicReaderSwitch/counts.txt"
static bool g_counts_dirty = false;
static Uint32 g_counts_last_save = 0;

static void counts_load(const char *comics_root) {
    FILE *f = fopen(COUNTS_PATH, "r");
    if (!f) return;

    char line[FB_MAX_NAME + 64];
    // 1re ligne : dossier auquel se rapportent ces compteurs.
    if (!fgets(line, sizeof(line), f)) { fclose(f); return; }
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
    if (strncmp(line, "root=", 5) != 0 || strcmp(line + 5, comics_root) != 0) { fclose(f); return; }

    int n = 0;
    while (n < FB_MAX_ENTRIES && fgets(line, sizeof(line), f)) {
        len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';

        int r = 0, t = 0, consumed = 0;
        if (sscanf(line, "%d\t%d\t%n", &r, &t, &consumed) < 2 || consumed <= 0) continue;
        if (line[consumed] == '\0' || t <= 0 || r < 0 || r > t) continue;

        CountCacheEntry *e = &g_count_cache[n++];
        snprintf(e->name, sizeof(e->name), "%s", line + consumed);
        e->read_count = r;
        e->total_count = t;
        e->valid = true;
        e->verified = false;
    }
    fclose(f);
}

static void counts_save(const char *comics_root) {
    FILE *f = fopen(COUNTS_PATH, "w");
    if (!f) return;
    fprintf(f, "root=%s\n", comics_root);
    for (int i = 0; i < FB_MAX_ENTRIES; i++) {
        if (g_count_cache[i].valid && g_count_cache[i].total_count > 0) {
            fprintf(f, "%d\t%d\t%s\n", g_count_cache[i].read_count, g_count_cache[i].total_count,
                    g_count_cache[i].name);
        }
    }
    fclose(f);
    g_counts_dirty = false;
    g_counts_last_save = SDL_GetTicks();
}

// Écrit le fichier s'il y a du nouveau, au plus toutes les 3 s (ou tout de
// suite avec force=true, par ex. à la fermeture).
static void counts_save_if_needed(const char *comics_root, bool force) {
    if (!g_counts_dirty) return;
    if (!force && SDL_GetTicks() - g_counts_last_save < 3000) return;
    counts_save(comics_root);
}

static int count_cache_find(const char *name) {
    for (int i = 0; i < FB_MAX_ENTRIES; i++) {
        if (g_count_cache[i].valid && strcmp(g_count_cache[i].name, name) == 0) return i;
    }
    return -1;
}

static void fill_count_strings(int index, int slot) {
    g_entry_counts[index][0] = '\0';
    g_entry_all_read[index] = false;
    int r = g_count_cache[slot].read_count, t = g_count_cache[slot].total_count;
    if (t > 0) {
        snprintf(g_entry_counts[index], sizeof(g_entry_counts[index]), "%d/%d", r, t);
        g_entry_all_read[index] = (r == t);
    }
}

// Recompte une œuvre dans le slot donné (ou un slot libre si slot < 0).
// Retourne le slot utilisé, ou -1 en cas d'échec.
static int recount_series(const FileBrowser *fb, int index, int slot) {
    char dir_path[FB_MAX_PATH];
    int w = snprintf(dir_path, sizeof(dir_path), "%s/%s", fb->base_path, fb->entries[index].name);
    if (w <= 0 || (size_t)w >= sizeof(dir_path)) return -1;

    if (slot < 0) {
        for (int i = 0; i < FB_MAX_ENTRIES; i++) {
            if (!g_count_cache[i].valid) { slot = i; break; }
        }
        if (slot < 0) slot = 0;
    }

    int r = 0, t = 0;
    count_series(dir_path, 3, &r, &t);

    bool changed = !g_count_cache[slot].valid || g_count_cache[slot].read_count != r
                || g_count_cache[slot].total_count != t
                || strcmp(g_count_cache[slot].name, fb->entries[index].name) != 0;
    snprintf(g_count_cache[slot].name, sizeof(g_count_cache[slot].name), "%s", fb->entries[index].name);
    g_count_cache[slot].read_count = r;
    g_count_cache[slot].total_count = t;
    g_count_cache[slot].valid = true;
    g_count_cache[slot].verified = true;
    if (changed) g_counts_dirty = true;
    return slot;
}

// Affiche le compteur d'une œuvre : valeur en cache (SD ou session) tout de
// suite si elle existe, sinon comptage (un par image au maximum).
static void ensure_count_loaded(const FileBrowser *fb, int index) {
    if (g_entry_count_ready[index]) return;
    if (!fb->entries[index].is_dir) { g_entry_count_ready[index] = true; return; }

    int slot = count_cache_find(fb->entries[index].name);
    if (slot < 0) {
        if (g_frame_count_loads >= FRAME_COUNT_LOAD_BUDGET) return; // réessaiera à l'image suivante
        g_frame_count_loads++;
        slot = recount_series(fb, index, -1);
        if (slot < 0) { g_entry_count_ready[index] = true; return; }
    }

    g_entry_count_ready[index] = true;
    fill_count_strings(index, slot);
}

// Revérifie (un recomptage par image au maximum) les œuvres affichées dont le
// compteur vient seulement du fichier sur la SD.
static void verify_visible_counts(const FileBrowser *fb, int first, int last) {
    if (g_frame_count_loads >= FRAME_COUNT_LOAD_BUDGET) return;
    for (int idx = first; idx < last && idx < fb->entry_count; idx++) {
        if (idx < 0 || !fb->entries[idx].is_dir) continue;
        int slot = count_cache_find(fb->entries[idx].name);
        if (slot < 0 || g_count_cache[slot].verified) continue;

        g_frame_count_loads++;
        slot = recount_series(fb, idx, slot);
        if (slot >= 0) fill_count_strings(idx, slot);
        return;
    }
}

// Place les œuvres épinglées en tête de la bibliothèque (ordre relatif conservé).
static FBEntry g_pin_tmp[FB_MAX_ENTRIES];
static void apply_pin_order(FileBrowser *fb) {
    int n = 0;
    for (int i = 0; i < fb->entry_count; i++) {
        if (pins_is_pinned(fb->entries[i].name)) g_pin_tmp[n++] = fb->entries[i];
    }
    if (n == 0 || n == fb->entry_count) return;
    for (int i = 0; i < fb->entry_count; i++) {
        if (!pins_is_pinned(fb->entries[i].name)) g_pin_tmp[n++] = fb->entries[i];
    }
    memcpy(fb->entries, g_pin_tmp, sizeof(FBEntry) * (size_t)fb->entry_count);
}

static void on_directory_changed(FileBrowser *fb) {
    // À la racine, on applique la recherche en cours (le scan vient de tout
    // remettre dans la liste), puis les épingles passent en tête.
    if (fb_is_at_root(fb) && g_search_query[0] != '\0') {
        fb_filter(fb, g_search_query);
    }
    if (fb_is_at_root(fb)) apply_pin_order(fb);
    reset_thumbnail_refs();
    refresh_entry_labels(fb);
}

// Rescanne la racine puis réapplique la recherche (après modification ou
// effacement de la requête).
static void rescan_library(FileBrowser *fb) {
    fb_scan(fb);
    on_directory_changed(fb);
}

// Ouvre le clavier système pour saisir la recherche. Retourne true si la
// requête a été modifiée.
static bool prompt_search(void) {
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) return false;

    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, UI->search_header);
    swkbdConfigSetInitialText(&kbd, g_search_query);
    swkbdConfigSetStringLenMax(&kbd, sizeof(g_search_query) - 1);

    char out[sizeof(g_search_query)] = "";
    Result rc = swkbdShow(&kbd, out, sizeof(out));
    swkbdClose(&kbd);
    if (R_FAILED(rc)) return false;

    strncpy(g_search_query, out, sizeof(g_search_query) - 1);
    g_search_query[sizeof(g_search_query) - 1] = '\0';
    return true;
}

// Après être entré dans un dossier, sélectionne automatiquement le premier
// chapitre marqué "en cours" (s'il y en a un), pour reprendre directement la
// lecture là où on s'était arrêté plutôt que de toujours repartir du début
// de la liste.
static void select_in_progress_entry(FileBrowser *fb) {
    for (int i = 0; i < fb->entry_count; i++) {
        if (g_entry_labels[i][0] != '\0' && strcmp(g_entry_labels[i], UI->progress_done) != 0) {
            fb->selected = i;
            return;
        }
    }
}

static void draw_rect(SDL_Renderer *r, int x, int y, int w, int h,
                       Uint8 red, Uint8 green, Uint8 blue, Uint8 alpha) {
    SDL_SetRenderDrawColor(r, red, green, blue, alpha);
    SDL_Rect rect = { x, y, w, h };
    SDL_RenderFillRect(r, &rect);
}

static void draw_rect_outline(SDL_Renderer *r, int x, int y, int w, int h,
                               Uint8 red, Uint8 green, Uint8 blue, Uint8 alpha, int thickness) {
    for (int t = 0; t < thickness; t++) {
        SDL_SetRenderDrawColor(r, red, green, blue, alpha);
        SDL_Rect rect = { x - t, y - t, w + 2 * t, h + 2 * t };
        SDL_RenderDrawRect(r, &rect);
    }
}

// Cache de textures de texte : sans lui, chaque texte était rasterisé par
// FreeType puis envoyé au GPU à CHAQUE image (des dizaines de fois par image).
#define TEXT_CACHE_SIZE 384
typedef struct {
    uint64_t key;
    SDL_Texture *tex;
    int w, h;
    unsigned long used;
    bool valid;
} TextSlot;
static TextSlot g_text_cache[TEXT_CACHE_SIZE];
static unsigned long g_text_tick = 0;

static void draw_text_ex(SDL_Renderer *r, TTF_Font *font, const char *text, int x, int y, SDL_Color color) {
    if (!font || !text || !text[0]) return;

    uint64_t color_bits = ((uint64_t)color.r << 24) | ((uint64_t)color.g << 16)
                        | ((uint64_t)color.b << 8) | (uint64_t)color.a;
    uint64_t key = fnv_hash(text, ((uint64_t)(uintptr_t)font * 1000003ULL) ^ (color_bits << 20));

    TextSlot *slot = NULL;
    TextSlot *victim = &g_text_cache[0];
    for (int i = 0; i < TEXT_CACHE_SIZE; i++) {
        TextSlot *c = &g_text_cache[i];
        if (c->valid && c->key == key) { slot = c; break; }
        if (!c->valid) {
            if (victim->valid) victim = c;
        } else if (victim->valid && c->used < victim->used) {
            victim = c;
        }
    }

    if (!slot) {
        SDL_Surface *surf = TTF_RenderUTF8_Blended(font, text, color);
        if (!surf) return;
        SDL_Texture *tex = SDL_CreateTextureFromSurface(r, surf);
        int w = surf->w, h = surf->h;
        SDL_FreeSurface(surf);
        if (!tex) return;

        if (victim->valid && victim->tex) SDL_DestroyTexture(victim->tex);
        victim->key = key;
        victim->tex = tex;
        victim->w = w;
        victim->h = h;
        victim->valid = true;
        slot = victim;
    }

    slot->used = ++g_text_tick;
    SDL_Rect dst = { x, y, slot->w, slot->h };
    SDL_RenderCopy(r, slot->tex, NULL, &dst);
}

static void draw_text(SDL_Renderer *r, const char *text, int x, int y, SDL_Color color) {
    draw_text_ex(r, g_font, text, x, y, color);
}

#define TRUNC_CACHE_SIZE 512
typedef struct { uint64_t key; char out[208]; bool valid; } TruncSlot;
static TruncSlot g_trunc_cache[TRUNC_CACHE_SIZE];

static void truncate_to_width_uncached(const char *text, int max_w, char *out, size_t outsize) {
    strncpy(out, text, outsize - 1);
    out[outsize - 1] = '\0';

    if (text_width(out) <= max_w) return;

    size_t len = strlen(out);
    while (len > 1) {
        len--;
        out[len] = '\0';
        char with_ellipsis[128];
        snprintf(with_ellipsis, sizeof(with_ellipsis), "%s…", out);
        if (text_width(with_ellipsis) <= max_w) {
            strncpy(out, with_ellipsis, outsize - 1);
            out[outsize - 1] = '\0';
            return;
        }
    }
}

// Version mémorisée : le résultat ne dépend que du texte et de la largeur.
static void truncate_to_width(const char *text, int max_w, char *out, size_t outsize) {
    uint64_t key = fnv_hash(text, (uint64_t)max_w * 131ULL + (uint64_t)outsize);
    TruncSlot *slot = &g_trunc_cache[key % TRUNC_CACHE_SIZE];
    if (slot->valid && slot->key == key && outsize <= sizeof(slot->out)) {
        snprintf(out, outsize, "%s", slot->out);
        return;
    }
    truncate_to_width_uncached(text, max_w, out, outsize);
    if (outsize <= sizeof(slot->out)) {
        slot->key = key;
        snprintf(slot->out, sizeof(slot->out), "%s", out);
        slot->valid = true;
    }
}

static void ensure_thumbnail_loaded(SDL_Renderer *renderer, const FileBrowser *fb, int index) {
    const FBEntry *e = &fb->entries[index];
    char full_path[FB_MAX_PATH];
    int written = snprintf(full_path, sizeof(full_path), "%s/%s", fb->base_path, e->name);
    if (written <= 0 || (size_t)written >= sizeof(full_path)) return;

    // Appelé à chaque image : la recherche dans le cache est quasi gratuite,
    // et ça garde la texture "récemment utilisée" (donc jamais évincée).
    g_thumb_textures[index] = thumb_cache_get(renderer, full_path, e->is_dir,
                                              GRID_TILE_W, GRID_COVER_H);
}

static void ensure_hero_thumbnail_loaded(SDL_Renderer *renderer, const FileBrowser *fb, int index) {
    g_hero_thumb_index = index;
    g_hero_thumb = NULL;
    if (index < 0 || index >= fb->entry_count) return;

    const FBEntry *e = &fb->entries[index];
    char full_path[FB_MAX_PATH];
    int written = snprintf(full_path, sizeof(full_path), "%s/%s", fb->base_path, e->name);
    if (written <= 0 || (size_t)written >= sizeof(full_path)) return;

    g_hero_thumb = thumb_cache_get(renderer, full_path, e->is_dir, HERO_COVER_W, HERO_COVER_H);
}

static void render_sidebar(SDL_Renderer *renderer) {
    draw_rect(renderer, 0, 0, SIDEBAR_W, SCREEN_H, 14, 14, 20, 255);

    SDL_Color title_color = { 235, 235, 235, 255 };
    SDL_Color accent = { 255, 210, 90, 255 };

    draw_text_ex(renderer, g_font_title, "Comic Reader", 28, 40, title_color);

    int menu_y = 130;
    draw_rect(renderer, 0, menu_y - 8, SIDEBAR_W, 44, 40, 40, 58, 255);
    draw_rect(renderer, 0, menu_y - 8, 4, 44, 255, 210, 90, 255);
    draw_text(renderer, UI->menu_library, 28, menu_y, accent);

    // Légende des touches, sous le titre du menu.
    SDL_Color gray = { 150, 150, 160, 255 };
    const char *legend[] = { UI->legend_open, UI->legend_search, UI->legend_pin,
                             UI->legend_settings, UI->legend_back, UI->legend_quit };
    for (int i = 0; i < 6; i++) {
        draw_text(renderer, legend[i], 28, 200 + i * 34, gray);
    }

    if (g_search_query[0] != '\0') {
        char shown[64];
        truncate_to_width(g_search_query, SIDEBAR_W - 48, shown, sizeof(shown));
        draw_text(renderer, UI->search_label, 28, 440, gray);
        draw_text(renderer, shown, 28, 472, accent);
        draw_text(renderer, UI->search_clear_hint, 28, 506, gray);
    }
}

static void render_library(SDL_Renderer *renderer, const FileBrowser *fb) {
    SDL_SetRenderDrawColor(renderer, 24, 24, 32, 255);
    SDL_RenderClear(renderer);

    render_sidebar(renderer);

    SDL_Color white  = { 235, 235, 235, 255 };
    SDL_Color gray   = { 150, 150, 160, 255 };
    SDL_Color accent = { 255, 210, 90, 255 };
    SDL_Color done_color = { 120, 200, 120, 255 };
    SDL_Color prog_color = { 120, 170, 220, 255 };

    int content_x = SIDEBAR_W + CONTENT_MARGIN;

    if (fb->entry_count == 0) {
        draw_text(renderer, g_search_query[0] != '\0' ? UI->search_none : UI->no_files_msg,
                   content_x, GRID_TOP, gray);
        draw_text(renderer, UI->parent_quit_footer, content_x, SCREEN_H - 34, gray);
        return;
    }

    int total_rows = (fb->entry_count + GRID_COLS - 1) / GRID_COLS;
    int available_h = SCREEN_H - GRID_TOP - GRID_FOOTER_H;
    int visible_rows = available_h / GRID_ROW_H;
    if (visible_rows < 1) visible_rows = 1;

    int selected_row = fb->selected / GRID_COLS;

    int scroll_row = selected_row - visible_rows / 2;
    if (scroll_row < 0) scroll_row = 0;
    if (scroll_row + visible_rows > total_rows) {
        scroll_row = total_rows - visible_rows;
        if (scroll_row < 0) scroll_row = 0;
    }

    for (int row = scroll_row; row < total_rows && row < scroll_row + visible_rows; row++) {
        for (int col = 0; col < GRID_COLS; col++) {
            int index = row * GRID_COLS + col;
            if (index >= fb->entry_count) break;

            ensure_thumbnail_loaded(renderer, fb, index);
            ensure_count_loaded(fb, index);

            int tile_x = content_x + col * (GRID_TILE_W + GRID_GAP);
            int tile_y = GRID_TOP + (row - scroll_row) * GRID_ROW_H;

            const FBEntry *e = &fb->entries[index];
            SDL_Texture *thumb = g_thumb_textures[index];

            if (thumb) {
                SDL_Rect dst = { tile_x, tile_y, GRID_TILE_W, GRID_COVER_H };
                SDL_RenderCopy(renderer, thumb, NULL, &dst);
            } else {
                draw_rect(renderer, tile_x, tile_y, GRID_TILE_W, GRID_COVER_H, 45, 45, 60, 255);
                char fallback[64];
                truncate_to_width(e->name, GRID_TILE_W - 20, fallback, sizeof(fallback));
                draw_text(renderer, fallback, tile_x + 10, tile_y + GRID_COVER_H / 2 - 12, gray);
            }

            if (pins_is_pinned(e->name)) {
                // Petit ruban doré dans le coin supérieur droit de la couverture.
                int rx = tile_x + GRID_TILE_W - 34;
                draw_rect(renderer, rx, tile_y, 26, 38, 255, 210, 90, 255);
                draw_rect(renderer, rx + 8, tile_y + 8, 10, 10, 90, 60, 0, 255);
            }

            if (index == fb->selected) {
                draw_rect_outline(renderer, tile_x, tile_y, GRID_TILE_W, GRID_COVER_H,
                                   255, 210, 90, 255, 4);
            }

            char title_display[64];
            truncate_to_width(e->name, GRID_TILE_W, title_display, sizeof(title_display));
            draw_text(renderer, title_display, tile_x, tile_y + GRID_COVER_H + 8,
                       index == fb->selected ? accent : white);

            if (g_entry_labels[index][0] != '\0') {
                bool is_done = (strcmp(g_entry_labels[index], UI->progress_done) == 0);
                SDL_Color badge_color = is_done ? done_color : prog_color;
                draw_text(renderer, g_entry_labels[index], tile_x,
                           tile_y + GRID_COVER_H + 8 + GRID_TITLE_H - 10, badge_color);
            } else if (g_entry_counts[index][0] != '\0') {
                SDL_Color count_color = g_entry_all_read[index] ? done_color : gray;
                draw_text(renderer, g_entry_counts[index], tile_x,
                           tile_y + GRID_COVER_H + 8 + GRID_TITLE_H + 4, count_color);
            }
        }
    }

    verify_visible_counts(fb, scroll_row * GRID_COLS, (scroll_row + visible_rows) * GRID_COLS);

    // Préchargement : quand les cases visibles sont prêtes, on prépare (une par
    // image) les rangées voisines pour que le défilement ne saccade pas.
    if (g_frame_thumb_loads < FRAME_THUMB_LOAD_BUDGET) {
        int ahead_first = (scroll_row + visible_rows) * GRID_COLS;
        for (int idx = ahead_first; idx < ahead_first + 2 * GRID_COLS && idx < fb->entry_count; idx++) {
            ensure_thumbnail_loaded(renderer, fb, idx);
        }
        int behind_first = (scroll_row - 1) * GRID_COLS;
        for (int idx = behind_first; idx < behind_first + GRID_COLS; idx++) {
            if (idx >= 0 && idx < fb->entry_count) ensure_thumbnail_loaded(renderer, fb, idx);
        }
    }
}

static void render_folder_detail(SDL_Renderer *renderer, const FileBrowser *fb) {
    SDL_SetRenderDrawColor(renderer, 20, 20, 28, 255);
    SDL_RenderClear(renderer);

    SDL_Color white  = { 235, 235, 235, 255 };
    SDL_Color gray   = { 150, 150, 160, 255 };
    SDL_Color accent = { 255, 210, 90, 255 };
    SDL_Color done_color = { 120, 200, 120, 255 };
    SDL_Color prog_color = { 120, 170, 220, 255 };

    const char *folder_name = strrchr(fb->base_path, '/');
    folder_name = folder_name ? folder_name + 1 : fb->base_path;
    draw_text_ex(renderer, g_font_title, folder_name, DETAIL_MARGIN, 20, white);

    if (fb->entry_count == 0) {
        draw_text(renderer, UI->detail_empty_msg, DETAIL_MARGIN, DETAIL_HEADER_H + 20, gray);
        draw_text(renderer, UI->parent_quit_footer, DETAIL_MARGIN, SCREEN_H - 34, gray);
        return;
    }

    ensure_hero_thumbnail_loaded(renderer, fb, fb->selected);

    int cover_y = DETAIL_HEADER_H;
    if (g_hero_thumb) {
        SDL_Rect dst = { DETAIL_MARGIN, cover_y, HERO_COVER_W, HERO_COVER_H };
        SDL_RenderCopy(renderer, g_hero_thumb, NULL, &dst);
    } else {
        draw_rect(renderer, DETAIL_MARGIN, cover_y, HERO_COVER_W, HERO_COVER_H, 45, 45, 60, 255);
    }
    draw_rect_outline(renderer, DETAIL_MARGIN, cover_y, HERO_COVER_W, HERO_COVER_H, 255, 210, 90, 255, 3);

    int list_x = DETAIL_MARGIN + HERO_COVER_W + DETAIL_LIST_GAP;
    int list_top = DETAIL_HEADER_H;
    int available_h = SCREEN_H - list_top - DETAIL_FOOTER_H;
    int visible_rows = available_h / DETAIL_ROW_H;
    if (visible_rows < 1) visible_rows = 1;

    int start = fb->selected - visible_rows / 2;
    if (start < 0) start = 0;
    if (start + visible_rows > fb->entry_count) {
        start = fb->entry_count - visible_rows;
        if (start < 0) start = 0;
    }

    int list_right_edge = SCREEN_W - DETAIL_MARGIN;

    for (int row = 0; row < visible_rows && start + row < fb->entry_count; row++) {
        int entry_index = start + row;
        int y = list_top + row * DETAIL_ROW_H;
        const FBEntry *e = &fb->entries[entry_index];

        bool is_selected = (entry_index == fb->selected);
        if (is_selected) {
            draw_rect(renderer, list_x - 10, y - 4, list_right_edge - list_x + 10,
                       DETAIL_ROW_H - 6, 45, 45, 65, 255);
        }

        draw_text(renderer, e->name, list_x, y, is_selected ? accent : white);

        if (g_entry_labels[entry_index][0] != '\0') {
            int name_w = text_width(e->name);
            int progress_x = list_x + name_w + 24;
            bool is_done = (strcmp(g_entry_labels[entry_index], UI->progress_done) == 0);
            SDL_Color color = is_done ? done_color : prog_color;

            int label_w = text_width(g_entry_labels[entry_index]);
            if (progress_x + label_w < list_right_edge) {
                draw_text(renderer, g_entry_labels[entry_index], progress_x, y, color);
            }
        }
    }

    // Barre de défilement visuelle (seulement si tout ne tient pas à l'écran).
    if (fb->entry_count > visible_rows) {
        int scrollbar_x = SCREEN_W - 14;
        int scrollbar_w = 6;
        SDL_SetRenderDrawColor(renderer, 60, 60, 75, 255);
        SDL_Rect track = { scrollbar_x, list_top, scrollbar_w, available_h };
        SDL_RenderFillRect(renderer, &track);

        float thumb_h_ratio = (float)visible_rows / (float)fb->entry_count;
        int thumb_h = (int)(available_h * thumb_h_ratio);
        if (thumb_h < 24) thumb_h = 24; // taille minimale pour rester visible/cliquable

        int max_start = fb->entry_count - visible_rows;
        float scroll_ratio = (max_start > 0) ? (float)start / (float)max_start : 0.0f;
        int thumb_y = list_top + (int)((available_h - thumb_h) * scroll_ratio);

        SDL_SetRenderDrawColor(renderer, 255, 210, 90, 255);
        SDL_Rect thumb = { scrollbar_x, thumb_y, scrollbar_w, thumb_h };
        SDL_RenderFillRect(renderer, &thumb);
    }

    draw_text(renderer, UI->detail_footer,
               DETAIL_MARGIN, SCREEN_H - 34, gray);
}

// Une page décodée, découpée en tuiles verticales si elle dépasse la taille
// maximale de texture du GPU (typiquement 16384 px). Les webtoons / pages
// "longue bande" font souvent 20 000 à 35 000 px de haut : sans découpe, la
// création de la texture échouait et la page restait vide.

static void pagetex_destroy(PageTex *pt) {
    if (!pt) return;
    for (int i = 0; i < pt->n; i++) {
        if (pt->tiles[i]) SDL_DestroyTexture(pt->tiles[i]);
    }
    free(pt);
}

static int pagetex_tile_limit(SDL_Renderer *renderer) {
    SDL_RendererInfo info;
    int limit = 16384;
    if (SDL_GetRendererInfo(renderer, &info) == 0 && info.max_texture_height > 0) {
        limit = info.max_texture_height;
    }
    return limit > 16384 ? 16384 : limit;
}

static PageTex *pagetex_from_surface(SDL_Renderer *renderer, SDL_Surface *surf) {
    PageTex *pt = calloc(1, sizeof(PageTex));
    if (!pt) return NULL;
    pt->w = surf->w;
    pt->h = surf->h;

    int tile_max = pagetex_tile_limit(renderer);
    if (surf->h <= tile_max) {
        pt->tiles[0] = SDL_CreateTextureFromSurface(renderer, surf);
        if (!pt->tiles[0]) { free(pt); return NULL; }
        pt->tile_h[0] = surf->h;
        pt->n = 1;
        return pt;
    }

    int y0 = 0;
    while (y0 < surf->h) {
        int th = SDL_min(tile_max, surf->h - y0);
        SDL_Texture *tex = NULL;
        if (pt->n < PAGETEX_MAX_TILES) {
            // "Vue" sur une tranche de la surface, sans copier les pixels.
            SDL_Surface *view = SDL_CreateRGBSurfaceWithFormatFrom(
                (Uint8 *)surf->pixels + (size_t)y0 * (size_t)surf->pitch,
                surf->w, th, surf->format->BitsPerPixel, surf->pitch, surf->format->format);
            if (view) {
                if (surf->format->palette) SDL_SetSurfacePalette(view, surf->format->palette);
                tex = SDL_CreateTextureFromSurface(renderer, view);
                SDL_FreeSurface(view);
            }
        }
        if (!tex) {
            printf("Création de la tuile %d échouée (page %dx%d): %s\n", pt->n, surf->w, surf->h, SDL_GetError());
            pagetex_destroy(pt);
            return NULL;
        }
        pt->tiles[pt->n] = tex;
        pt->tile_h[pt->n] = th;
        pt->n++;
        y0 += th;
    }
    return pt;
}

// Dessine la page entière dans `dst` (rectangle de l'image complète), en
// ignorant les tuiles hors de l'écran (hauteur visible : clip_h).
static void pagetex_draw(SDL_Renderer *renderer, PageTex *pt, const SDL_Rect *dst, int clip_h) {
    if (!pt) return;
    if (pt->n == 1) {
        SDL_RenderCopy(renderer, pt->tiles[0], NULL, dst);
        return;
    }
    int y0 = 0;
    for (int i = 0; i < pt->n; i++) {
        int top = dst->y + (int)((long long)dst->h * y0 / pt->h);
        int bottom = dst->y + (int)((long long)dst->h * (y0 + pt->tile_h[i]) / pt->h);
        y0 += pt->tile_h[i];
        if (bottom <= 0 || top >= clip_h) continue;
        SDL_Rect d = { dst->x, top, dst->w, bottom - top };
        SDL_RenderCopy(renderer, pt->tiles[i], NULL, &d);
    }
}

static PageTex *decode_page_to_texture(SDL_Renderer *renderer, void *data, size_t size) {
    SDL_RWops *rw = SDL_RWFromMem(data, (int)size);
    if (!rw) {
        free(data);
        return NULL;
    }

    SDL_Surface *surf = IMG_Load_RW(rw, 1);
    free(data);

    if (!surf) {
        printf("IMG_Load_RW a échoué: %s\n", IMG_GetError());
        return NULL;
    }

    PageTex *pt = pagetex_from_surface(renderer, surf);
    SDL_FreeSurface(surf);
    return pt;
}

static void load_current_page(SDL_Renderer *renderer, ComicArchive *ar, PageTex **out_tex) {
    if (*out_tex) {
        pagetex_destroy(*out_tex);
        *out_tex = NULL;
    }

    void *data = NULL;
    size_t size = 0;
    if (!ar_extract_page(ar, ar->current_page, &data, &size)) {
        printf("Extraction de la page %d échouée\n", ar->current_page);
        return;
    }

    *out_tex = decode_page_to_texture(renderer, data, size);

    g_page_rotated = false;
    if (*out_tex) {
        int tw = (*out_tex)->w, th = (*out_tex)->h;
        bool wide = (th > 0 && (float)tw > (float)th * 1.1f);
        g_page_rotated = wide && g_double_auto && g_view_portrait && (*out_tex)->n == 1;
        g_fit_pending = wide; // double page : on la montre en entier d'emblée
    }
}

static StripSlot g_strip[STRIP_WINDOW];
static float g_strip_scroll = 0.0f;

static void strip_clear_slot(int i) {
    if (g_strip[i].tex) {
        pagetex_destroy(g_strip[i].tex);
        g_strip[i].tex = NULL;
    }
    g_strip[i].page_index = -1;
    g_strip[i].draw_h = 0;
}

static void strip_clear_all(void) {
    for (int i = 0; i < STRIP_WINDOW; i++) strip_clear_slot(i);
    g_strip_scroll = 0.0f;
}

// Largeur de référence utilisée pour mettre les pages à l'échelle en mode
// défilement — correspond à la largeur d'affichage actuelle (paysage ou
// portrait tourné), mise à jour à chaque appel de strip_reset.
static int g_strip_render_w = SCREEN_W;

static void strip_load_slot(SDL_Renderer *renderer, ComicArchive *ar, int slot_i, int page_index) {
    strip_clear_slot(slot_i);
    if (page_index < 0 || page_index >= ar->page_count) return;

    void *data = NULL;
    size_t size = 0;
    if (!ar_extract_page(ar, page_index, &data, &size)) return;

    PageTex *tex = decode_page_to_texture(renderer, data, size);
    if (!tex) return;

    int tw = tex->w, th = tex->h;
    int draw_h = (th > 0 && tw > 0) ? (int)((float)th * ((float)g_strip_render_w / (float)tw)) : SCREEN_H;

    g_strip[slot_i].page_index = page_index;
    g_strip[slot_i].tex = tex;
    g_strip[slot_i].draw_h = draw_h;
}

// Changement d'orientation en mode défilement : les textures sont déjà en
// mémoire et ne dépendent pas de la largeur d'affichage, seule la hauteur
// affichée change. On la recalcule au lieu de tout réextraire et redécoder
// (5 pages + réouverture de l'archive, soit plusieurs secondes sur la Switch).
static void strip_rescale(int new_render_w) {
    if (new_render_w == g_strip_render_w || g_strip_render_w <= 0) {
        g_strip_render_w = new_render_w;
        return;
    }

    float ratio = (float)new_render_w / (float)g_strip_render_w;
    for (int i = 0; i < STRIP_WINDOW; i++) {
        if (g_strip[i].page_index < 0 || !g_strip[i].tex) continue;
        int tw = g_strip[i].tex->w, th = g_strip[i].tex->h;
        if (tw > 0 && th > 0) {
            g_strip[i].draw_h = (int)((float)th * ((float)new_render_w / (float)tw));
        }
    }
    g_strip_scroll *= ratio; // garde la même position relative dans la page
    g_strip_render_w = new_render_w;
}

static void strip_reset(SDL_Renderer *renderer, ComicArchive *ar, int render_w) {
    g_strip_render_w = render_w;
    for (int i = 0; i < STRIP_WINDOW; i++) {
        strip_load_slot(renderer, ar, i, ar->current_page + (i - STRIP_CENTER));
    }
    g_strip_scroll = 0.0f;
}

static void strip_shift_forward(SDL_Renderer *renderer, ComicArchive *ar) {
    if (g_strip[STRIP_CENTER + 1].page_index < 0) return;

    int old_center_h = g_strip[STRIP_CENTER].draw_h;

    strip_clear_slot(0);
    for (int i = 0; i < STRIP_WINDOW - 1; i++) {
        g_strip[i] = g_strip[i + 1];
    }
    g_strip[STRIP_WINDOW - 1].tex = NULL;
    g_strip[STRIP_WINDOW - 1].page_index = -1;
    g_strip[STRIP_WINDOW - 1].draw_h = 0;

    ar->current_page = g_strip[STRIP_CENTER].page_index;
    strip_load_slot(renderer, ar, STRIP_WINDOW - 1, ar->current_page + (STRIP_WINDOW - 1 - STRIP_CENTER));

    g_strip_scroll -= old_center_h;
    save_current_progress(ar);
}

static void strip_shift_backward(SDL_Renderer *renderer, ComicArchive *ar) {
    if (g_strip[STRIP_CENTER - 1].page_index < 0) return;

    int old_before_center_h = g_strip[STRIP_CENTER - 1].draw_h;

    strip_clear_slot(STRIP_WINDOW - 1);
    for (int i = STRIP_WINDOW - 1; i > 0; i--) {
        g_strip[i] = g_strip[i - 1];
    }
    g_strip[0].tex = NULL;
    g_strip[0].page_index = -1;
    g_strip[0].draw_h = 0;

    ar->current_page = g_strip[STRIP_CENTER].page_index;
    strip_load_slot(renderer, ar, 0, ar->current_page - STRIP_CENTER);

    g_strip_scroll += old_before_center_h;
    save_current_progress(ar);
}

static void strip_apply_scroll(SDL_Renderer *renderer, ComicArchive *ar, float delta) {
    g_strip_scroll += delta;

    if (g_strip[STRIP_CENTER - 1].page_index < 0 && g_strip_scroll < 0.0f) {
        g_strip_scroll = 0.0f;
    }
    if (g_strip[STRIP_CENTER + 1].page_index < 0) {
        float max_scroll = (float)g_strip[STRIP_CENTER].draw_h - (float)SCREEN_H;
        if (max_scroll < 0.0f) max_scroll = 0.0f;
        if (g_strip_scroll > max_scroll) g_strip_scroll = max_scroll;
    }

    while (g_strip_scroll >= (float)g_strip[STRIP_CENTER].draw_h && g_strip[STRIP_CENTER + 1].page_index >= 0) {
        strip_shift_forward(renderer, ar);
    }
    while (g_strip_scroll < 0.0f && g_strip[STRIP_CENTER - 1].page_index >= 0) {
        strip_shift_backward(renderer, ar);
    }
    if (g_strip_scroll < 0.0f) g_strip_scroll = 0.0f;
}

static float min_zoom_for_texture(PageTex *tex, int rw, int rh) {
    if (!tex) return ZOOM_MIN;
    int tw = tex->w, th = tex->h;
    if (tw <= 0 || th <= 0) return ZOOM_MIN;
    if (g_page_rotated) { int t = tw; tw = th; th = t; } // dimensions à l'écran

    float cover_scale = (float)rh / th;
    float fit_scale = SDL_min((float)rw / tw, (float)rh / th);
    return fit_scale / cover_scale;
}

static void render_reader_bar(SDL_Renderer *renderer, int page_index, int page_count, ReadMode mode,
                               int rw, int rh) {
    SDL_Color gray = { 150, 150, 160, 255 };
    SDL_Color accent = { 255, 210, 90, 255 };
    SDL_Color white = { 235, 235, 235, 255 };

    int bar_top_y = BAR_TOP_Y(rh);
    int mode_button_y = MODE_BUTTON_Y(rh);
    int bar_track_y = BAR_TRACK_Y(rh);

    SDL_SetRenderDrawColor(renderer, 10, 10, 14, 190);
    SDL_Rect overlay = { 0, bar_top_y, rw, BAR_OVERLAY_H };
    SDL_RenderFillRect(renderer, &overlay);

    char page_counter[32];
    snprintf(page_counter, sizeof(page_counter), UI->page_counter_fmt, page_index + 1, page_count);
    draw_text(renderer, page_counter, BAR_MARGIN, bar_top_y + 8, white);

    draw_rect_outline(renderer, MODE_BUTTON_X, mode_button_y, MODE_BUTTON_W, MODE_BUTTON_H,
                       255, 210, 90, 255, 2);
    const char *mode_label = (mode == READ_MODE_PAGE) ? UI->mode_label_page : UI->mode_label_strip;
    int mode_label_w = text_width(mode_label);
    draw_text(renderer, mode_label, MODE_BUTTON_X + (MODE_BUTTON_W - mode_label_w) / 2,
               mode_button_y + 5, accent);

    // L'aide à droite n'a pas la place en portrait (720 px) : elle recouvrirait
    // le compteur et le bouton de mode. Toutes les touches sont dans Réglages > Touches.
    const char *hint = (mode == READ_MODE_PAGE) ? UI->reader_hint_page : UI->reader_hint_strip;
    int hint_w = text_width(hint);
    int hint_x = rw - BAR_MARGIN - hint_w;
    if (hint_x >= MODE_BUTTON_X + MODE_BUTTON_W + 20) {
        draw_text(renderer, hint, hint_x, bar_top_y + 8, gray);
    }

    int track_left = BAR_MARGIN;
    int track_right = rw - BAR_MARGIN;
    SDL_SetRenderDrawColor(renderer, 70, 70, 85, 255);
    SDL_Rect track = { track_left, bar_track_y - BAR_TRACK_H / 2, track_right - track_left, BAR_TRACK_H };
    SDL_RenderFillRect(renderer, &track);

    float progress_fraction = (page_count > 1) ? (float)page_index / (float)(page_count - 1) : 0.0f;
    int filled_w = (int)((track_right - track_left) * progress_fraction);
    SDL_SetRenderDrawColor(renderer, 255, 210, 90, 255);
    SDL_Rect filled = { track_left, bar_track_y - BAR_TRACK_H / 2, filled_w, BAR_TRACK_H };
    SDL_RenderFillRect(renderer, &filled);

    int thumb_x = track_left + filled_w;
    SDL_SetRenderDrawColor(renderer, 255, 230, 150, 255);
    SDL_Rect thumb = { thumb_x - BAR_THUMB_R, bar_track_y - BAR_THUMB_R,
                       BAR_THUMB_R * 2, BAR_THUMB_R * 2 };
    SDL_RenderFillRect(renderer, &thumb);
}

static void render_reader(SDL_Renderer *renderer, PageTex *tex, int page_index,
                           int page_count, float zoom, float *pan_x, float *pan_y, bool bar_visible,
                           int rw, int rh) {
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);

    if (tex) {
        int tex_w = tex->w, tex_h = tex->h;

        // Dimensions de la page telle qu'elle apparaît à l'écran (échangées si
        // la page est pivotée de 90°).
        int eff_w = g_page_rotated ? tex_h : tex_w;
        int eff_h = g_page_rotated ? tex_w : tex_h;

        float base_scale = (float)rh / eff_h;
        int draw_w = (int)(eff_w * base_scale * zoom);
        int draw_h = (int)(eff_h * base_scale * zoom);

        float max_pan_x = (draw_w > rw) ? (draw_w - rw) / 2.0f : 0.0f;
        float max_pan_y = (draw_h > rh) ? (draw_h - rh) / 2.0f : 0.0f;

        if (*pan_x > max_pan_x) *pan_x = max_pan_x;
        if (*pan_x < -max_pan_x) *pan_x = -max_pan_x;
        if (*pan_y > max_pan_y) *pan_y = max_pan_y;
        if (*pan_y < -max_pan_y) *pan_y = -max_pan_y;

        SDL_Rect dst = {
            (rw - draw_w) / 2 + (int)*pan_x,
            (rh - draw_h) / 2 + (int)*pan_y,
            draw_w, draw_h
        };
        if (g_page_rotated && tex->n == 1) {
            // On dessine la texture non pivotée (dimensions inversées) autour
            // du même centre, et SDL la tourne de 90° dans le sens horaire.
            SDL_Rect raw = { dst.x + (draw_w - draw_h) / 2, dst.y + (draw_h - draw_w) / 2, draw_h, draw_w };
            SDL_RenderCopyEx(renderer, tex->tiles[0], NULL, &raw, 90.0, NULL, SDL_FLIP_NONE);
        } else {
            pagetex_draw(renderer, tex, &dst, rh);
        }
    } else {
        SDL_Color gray = { 150, 150, 160, 255 };
        draw_text(renderer, UI->reader_error_page, 40, rh / 2, gray);
    }

    if (bar_visible) {
        render_reader_bar(renderer, page_index, page_count, READ_MODE_PAGE, rw, rh);
    }
}

static void render_reader_strip(SDL_Renderer *renderer, int page_count, bool bar_visible,
                                 float zoom, float *pan_x, int rw, int rh) {
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);

    int draw_w = (int)(rw * zoom);
    float max_pan_x = (draw_w > rw) ? (draw_w - rw) / 2.0f : 0.0f;
    if (*pan_x > max_pan_x) *pan_x = max_pan_x;
    if (*pan_x < -max_pan_x) *pan_x = -max_pan_x;
    int x_pos = (rw - draw_w) / 2 + (int)*pan_x;

    float y_cursor = -g_strip_scroll * zoom;
    for (int i = 0; i < STRIP_CENTER; i++) {
        if (g_strip[i].page_index >= 0) {
            y_cursor -= (float)g_strip[i].draw_h * zoom;
        }
    }

    for (int i = 0; i < STRIP_WINDOW; i++) {
        if (g_strip[i].page_index < 0 || !g_strip[i].tex) continue;

        int slot_draw_h = (int)((float)g_strip[i].draw_h * zoom);
        SDL_Rect dst = { x_pos, (int)y_cursor, draw_w, slot_draw_h };
        if (dst.y + dst.h > 0 && dst.y < rh) {
            pagetex_draw(renderer, g_strip[i].tex, &dst, rh);
        }
        y_cursor += (float)slot_draw_h;
    }

    int current_page = g_strip[STRIP_CENTER].page_index >= 0 ? g_strip[STRIP_CENTER].page_index : 0;
    if (bar_visible) {
        render_reader_bar(renderer, current_page, page_count, READ_MODE_STRIP, rw, rh);
    }
}

static int page_from_bar_x(int x, int page_count, int rw) {
    if (page_count <= 1) return 0;

    int track_left = BAR_MARGIN;
    int track_right = rw - BAR_MARGIN;

    float fraction = (float)(x - track_left) / (float)(track_right - track_left);
    if (fraction < 0.0f) fraction = 0.0f;
    if (fraction > 1.0f) fraction = 1.0f;

    int target = (int)(fraction * (page_count - 1) + 0.5f);
    if (target < 0) target = 0;
    if (target >= page_count) target = page_count - 1;
    return target;
}

static float touch_distance(int x1, int y1, int x2, int y2) {
    float dx = (float)(x2 - x1);
    float dy = (float)(y2 - y1);
    return SDL_sqrtf(dx * dx + dy * dy);
}

static void save_current_progress(const ComicArchive *ar) {
    if (ar->page_count > 0) {
        progress_save(ar->archive_path, ar->current_page, ar->page_count);
    }
}

// Index du prochain chapitre (fichier, pas dossier) après la sélection
// courante, ou -1 s'il n'y en a pas.
static int find_next_chapter(const FileBrowser *fb) {
    for (int i = fb->selected + 1; i < fb->entry_count; i++) {
        if (!fb->entries[i].is_dir) return i;
    }
    return -1;
}

// En mode défilement : vrai si on est déjà tout en bas de la dernière page.
static bool strip_at_end(void) {
    if (g_strip[STRIP_CENTER + 1].page_index >= 0) return false;
    float max_scroll = (float)g_strip[STRIP_CENTER].draw_h - (float)SCREEN_H;
    if (max_scroll < 0.0f) max_scroll = 0.0f;
    return g_strip_scroll >= max_scroll - 1.0f;
}

// Invite affichée par-dessus le lecteur à la fin d'un chapitre.
static void render_end_prompt(SDL_Renderer *renderer, int rw, int rh, bool has_next) {
    const char *title = has_next ? UI->end_title_next : UI->end_title_last;
    const char *hint = has_next ? UI->end_hint_next : UI->end_hint_last;
    int tw = text_width(title), hw = text_width(hint);
    int box_w = (tw > hw ? tw : hw) + 80;
    if (box_w > rw - 20) box_w = rw - 20;
    int box_h = 110;
    int box_x = (rw - box_w) / 2;
    int box_y = (rh - box_h) / 2;

    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer, 20, 20, 30, 235);
    SDL_Rect box = { box_x, box_y, box_w, box_h };
    SDL_RenderFillRect(renderer, &box);
    SDL_SetRenderDrawColor(renderer, 255, 210, 90, 255);
    SDL_RenderDrawRect(renderer, &box);

    SDL_Color gold = { 255, 210, 90, 255 };
    SDL_Color white = { 255, 255, 255, 255 };
    draw_text(renderer, title, box_x + (box_w - tw) / 2, box_y + 22, gold);
    draw_text(renderer, hint, box_x + (box_w - hw) / 2, box_y + 66, white);
}

// Filtre chaud : multiplie l'écran par une teinte orangée (moins de lumière
// bleue). Appliqué juste avant l'affichage, donc valable partout.
static void apply_warm_filter(SDL_Renderer *renderer) {
    static const Uint8 tint[WARM_LEVELS][3] = {
        { 255, 255, 255 },
        { 255, 235, 205 },
        { 255, 215, 165 },
        { 255, 195, 125 },
        { 255, 170,  90 },
    };
    if (g_warm_level <= 0 || g_warm_level >= WARM_LEVELS) return;

    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_MOD);
    SDL_SetRenderDrawColor(renderer, tint[g_warm_level][0], tint[g_warm_level][1], tint[g_warm_level][2], 255);
    SDL_RenderFillRect(renderer, NULL);
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
}

#define SETTINGS_ITEM_COUNT 5

static void render_settings(SDL_Renderer *renderer, const char *comics_dir, int selected) {
    SDL_SetRenderDrawColor(renderer, 20, 20, 28, 255);
    SDL_RenderClear(renderer);

    SDL_Color white  = { 235, 235, 235, 255 };
    SDL_Color gray   = { 150, 150, 160, 255 };
    SDL_Color accent = { 255, 210, 90, 255 };

    draw_text_ex(renderer, g_font_title, UI->settings_title, 60, 40, white);

    for (int i = 0; i < SETTINGS_ITEM_COUNT; i++) {
        int y = 125 + i * 100;
        bool is_sel = (i == selected);
        draw_rect(renderer, 40, y - 10, SCREEN_W - 80, 86, is_sel ? 50 : 32, is_sel ? 50 : 32, is_sel ? 75 : 44, 255);
        if (is_sel) draw_rect(renderer, 40, y - 10, 5, 86, 255, 210, 90, 255);

        const char *label = (i == 0) ? UI->settings_dir_label
                          : (i == 1) ? UI->settings_filter_label
                          : (i == 2) ? UI->settings_double_label
                          : (i == 3) ? UI->settings_speed_label
                          : UI->settings_controls_label;
        draw_text(renderer, label, 70, y, is_sel ? accent : white);

        if (i == 4) {
            draw_text(renderer, UI->settings_controls_hint, 70, y + 38, gray);
        } else if (i == 3) {
            char value[64];
            snprintf(value, sizeof(value), UI->settings_speed_fmt, g_scroll_speed + 1,
                     SCROLL_SPEED_LEVELS, (double)k_scroll_speed_mult[g_scroll_speed]);
            draw_text(renderer, value, 70, y + 38, gray);
            for (int k = 0; k < SCROLL_SPEED_LEVELS; k++) {
                int bx = SCREEN_W - 80 - (SCROLL_SPEED_LEVELS - k) * 40;
                if (k <= g_scroll_speed) draw_rect(renderer, bx, y + 36, 30, 22, 255, 210, 90, 255);
                else draw_rect(renderer, bx, y + 36, 30, 22, 70, 70, 85, 255);
            }
        } else if (i == 2) {
            draw_text(renderer, g_double_auto ? UI->settings_double_on : UI->settings_double_off,
                       70, y + 38, g_double_auto ? accent : gray);
        } else if (i == 0) {
            char shown[200];
            truncate_to_width(comics_dir, SCREEN_W - 180, shown, sizeof(shown));
            draw_text(renderer, shown, 70, y + 38, gray);
        } else if (g_warm_level == 0) {
            draw_text(renderer, UI->settings_filter_off, 70, y + 38, gray);
        } else {
            char value[48];
            snprintf(value, sizeof(value), UI->settings_filter_fmt, g_warm_level, WARM_LEVELS - 1);
            draw_text(renderer, value, 70, y + 38, gray);

            // Petite jauge à blocs pour visualiser le niveau.
            for (int k = 1; k < WARM_LEVELS; k++) {
                int bx = SCREEN_W - 80 - (WARM_LEVELS - k) * 40;
                if (k <= g_warm_level) draw_rect(renderer, bx, y + 36, 30, 22, 255, 210, 90, 255);
                else draw_rect(renderer, bx, y + 36, 30, 22, 70, 70, 85, 255);
            }
        }
    }

    draw_text(renderer, UI->settings_footer, 40, SCREEN_H - 40, gray);
}

static void render_controls(SDL_Renderer *renderer) {
    SDL_SetRenderDrawColor(renderer, 20, 20, 28, 255);
    SDL_RenderClear(renderer);

    SDL_Color white  = { 235, 235, 235, 255 };
    SDL_Color gray   = { 150, 150, 160, 255 };
    SDL_Color accent = { 255, 210, 90, 255 };

    draw_text_ex(renderer, g_font_title, UI->controls_title, 60, 30, white);

    // Deux colonnes ; "\f" dans la liste passe à la colonne suivante.
    int col = 0;
    int y = 110;
    for (int i = 0; i < UI->controls_line_count; i++) {
        const char *line = UI->controls_lines[i];
        if (line[0] == '\f') { col++; y = 110; continue; }

        int x = 60 + col * 600;
        if (line[0] == '#') {
            if (y > 110) y += 14;
            draw_text(renderer, line + 1, x, y, accent);
            draw_rect(renderer, x, y + 30, 520, 2, 90, 80, 40, 255);
            y += 40;
        } else {
            draw_text(renderer, line, x + 10, y, white);
            y += 30;
        }
    }

    draw_text(renderer, UI->controls_footer, 60, SCREEN_H - 40, gray);
}

static bool run_folder_picker(SDL_Renderer *renderer, SDL_GameController *pad,
                               char *out_path, size_t out_size, bool allow_cancel) {
    FileBrowser picker;
    if (!fb_init(&picker, "/")) {
        strncpy(out_path, "/", out_size - 1);
        out_path[out_size - 1] = '\0';
        return true;
    }

    // Les boutons sont considérés comme déjà enfoncés au départ : sinon l'appui
    // qui a ouvert le sélecteur (A dans les réglages) serait pris pour un clic.
    bool prev_up = true, prev_down = true, prev_a = true, prev_b = true, prev_plus = true, prev_minus = true;
    bool running = true;
    bool confirmed = false;

    while (running) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT) running = false;
        }

        bool up = false, down = false, a = false, b = false, plus = false, minus = false;
        if (pad) {
            up   = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_UP)
                || SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY) < -16000;
            down = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN)
                || SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY) > 16000;
            a    = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_B);
            b    = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_A);
            plus = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_START);
            minus = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_BACK);
        }

        if (up && !prev_up) fb_move_selection(&picker, -1);
        if (down && !prev_down) fb_move_selection(&picker, 1);

        if (a && !prev_a) {
            if (fb_selected_is_dir(&picker)) {
                fb_enter_selected(&picker);
            }
        }
        if (b && !prev_b) {
            fb_go_parent(&picker);
        }
        if (plus && !prev_plus) {
            confirmed = true;
            running = false;
        }
        if (allow_cancel && minus && !prev_minus) {
            running = false;
        }

        prev_up = up; prev_down = down; prev_a = a; prev_b = b; prev_plus = plus; prev_minus = minus;

        SDL_SetRenderDrawColor(renderer, 20, 20, 28, 255);
        SDL_RenderClear(renderer);

        SDL_Color white  = { 235, 235, 235, 255 };
        SDL_Color gray   = { 150, 150, 160, 255 };
        SDL_Color accent = { 255, 210, 90, 255 };

        draw_text_ex(renderer, g_font_title, UI->picker_title, 40, 20, white);
        draw_text(renderer, picker.base_path, 40, 70, gray);

        int row_height = 40;
        int list_top = 110;
        int visible_rows = (SCREEN_H - list_top - 60) / row_height;
        if (visible_rows < 1) visible_rows = 1;

        if (picker.entry_count == 0) {
            draw_text(renderer, "(dossier vide)", 40, list_top, gray);
        } else {
            int start = picker.selected - visible_rows / 2;
            if (start < 0) start = 0;
            if (start + visible_rows > picker.entry_count) {
                start = picker.entry_count - visible_rows;
                if (start < 0) start = 0;
            }

            for (int i = start; i < picker.entry_count && i < start + visible_rows; i++) {
                int y = list_top + (i - start) * row_height;
                bool is_selected = (i == picker.selected);
                if (is_selected) {
                    draw_rect(renderer, 30, y - 4, SCREEN_W - 60, row_height - 6, 60, 60, 90, 255);
                }
                draw_text(renderer, picker.entries[i].name, 50, y, is_selected ? accent : white);
            }
        }

        draw_text(renderer, allow_cancel ? UI->picker_footer_cancel : UI->picker_footer,
                   40, SCREEN_H - 40, gray);

        apply_warm_filter(renderer);
        SDL_RenderPresent(renderer);
    }

    // Attend que "+" soit relâché, sinon l'appui qui valide le dossier serait
    // lu comme "quitter" par la boucle principale.
    if (pad) {
        for (int i = 0; i < 300 && SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_START); i++) {
            SDL_Event drain;
            while (SDL_PollEvent(&drain)) {}
            SDL_Delay(10);
        }
    }

    if (confirmed) {
        strncpy(out_path, picker.base_path, out_size - 1);
        out_path[out_size - 1] = '\0';
    }
    return confirmed;
}

int main(int argc, char *argv[]) {
    consoleDebugInit(debugDevice_SVC);

    UI = get_ui_strings(detect_system_language());

    Result pl_rc = plInitialize(PlServiceType_User);
    if (R_FAILED(pl_rc)) {
        printf("plInitialize a échoué: 0x%x\n", pl_rc);
    }

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
        printf("SDL_Init a échoué: %s\n", SDL_GetError());
        return 1;
    }

    if (TTF_Init() != 0) {
        printf("TTF_Init a échoué: %s\n", TTF_GetError());
    }

    int img_flags = IMG_INIT_JPG | IMG_INIT_PNG | IMG_INIT_WEBP;
    if ((IMG_Init(img_flags) & img_flags) != img_flags) {
        printf("IMG_Init n'a pas pu charger tous les décodeurs: %s\n", IMG_GetError());
    }

    SDL_Window *window = SDL_CreateWindow("Comic Reader",
        SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
        SCREEN_W, SCREEN_H, SDL_WINDOW_SHOWN);

    SDL_Renderer *renderer = SDL_CreateRenderer(window, -1,
        SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

    // Canevas portrait utilisé uniquement en lecture, quand l'utilisateur
    // bascule en mode tourné à 90° (voir touche "-").
    SDL_Texture *canvas_tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA8888,
                                                  SDL_TEXTUREACCESS_TARGET, CANVAS_W, CANVAS_H);
    if (canvas_tex) {
        SDL_SetTextureBlendMode(canvas_tex, SDL_BLENDMODE_BLEND);
    } else {
        printf("Impossible de créer le canevas portrait: %s\n", SDL_GetError());
    }
    bool rotated = false; // mode paysage/portrait tourné, actif seulement en lecture

    load_system_font();

    SDL_GameController *pad = NULL;
    if (SDL_NumJoysticks() > 0) {
        pad = SDL_GameControllerOpen(0);
    }

    char comics_dir[FB_MAX_PATH];
    if (!config_load_comics_dir(comics_dir, sizeof(comics_dir))) {
        if (!run_folder_picker(renderer, pad, comics_dir, sizeof(comics_dir), false)) {
            if (pad) SDL_GameControllerClose(pad);
            if (g_font) TTF_CloseFont(g_font);
            if (g_font_title) TTF_CloseFont(g_font_title);
            IMG_Quit();
            TTF_Quit();
            SDL_DestroyRenderer(renderer);
            SDL_DestroyWindow(window);
            SDL_Quit();
            plExit();
            return 0;
        }
        config_save_comics_dir(comics_dir);
    }

    pins_load();
    g_double_auto = config_load_double_pages();
    g_scroll_speed = config_load_scroll_speed();
    if (g_scroll_speed < 0 || g_scroll_speed >= SCROLL_SPEED_LEVELS) g_scroll_speed = 2;
    g_warm_level = config_load_warm_filter();
    if (g_warm_level < 0 || g_warm_level >= WARM_LEVELS) g_warm_level = 0;

    FileBrowser fb;
    if (!fb_init(&fb, comics_dir)) {
        printf("Impossible d'ouvrir %s — vérifie qu'il existe sur la SD.\n", comics_dir);
    }
    counts_load(comics_dir);
    on_directory_changed(&fb);

    ComicArchive ar;
    memset(&ar, 0, sizeof(ar));
    PageTex *page_tex = NULL;

    float zoom = ZOOM_MIN;
    float pan_x = 0.0f, pan_y = 0.0f;

    AppState state = APP_STATE_BROWSER;
    ReadMode read_mode = READ_MODE_PAGE;
    bool running = true;
    bool prev_up = false, prev_down = false, prev_left = false, prev_right = false,
         prev_a = false, prev_b = false, prev_plus = false, prev_l = false,
         prev_r = false, prev_r3 = false, prev_y_btn = false, prev_x_btn = false,
         prev_minus = false;

    bool bar_visible = true;
    int settings_sel = 0;
    bool end_prompt = false; // invite "chapitre suivant" affichée en fin de chapitre

    // Répétition automatique haut/bas dans la liste d'un dossier : compte le
    // nombre d'images consécutives où la touche/le stick reste maintenu.
    int detail_up_hold = 0, detail_down_hold = 0;
    #define DETAIL_REPEAT_DELAY_FRAMES 18   // ~0.3s avant que la répétition démarre
    #define DETAIL_REPEAT_INTERVAL_FRAMES 5 // puis un déplacement toutes les ~5 images

    bool bar_dragging = false;
    int drag_target_page = 0;
    bool strip_touch_dragging = false;
    int strip_last_touch_y = 0;

    SDL_FingerID swipe_finger_id = -1;
    int swipe_start_x = 0, swipe_start_y = 0;
    int swipe_last_x = 0, swipe_last_y = 0;
    bool swipe_active = false;

    SDL_FingerID pinch_finger2_id = -1;
    int pinch_x1 = 0, pinch_y1 = 0, pinch_x2 = 0, pinch_y2 = 0;
    float pinch_last_distance = 0.0f;
    bool pinching = false;

    while (running) {
        SDL_Event event;
        int events_this_frame = 0;
        g_frame_thumb_loads = 0;
        g_frame_count_loads = 0;
        counts_save_if_needed(comics_dir, false);
        while (SDL_PollEvent(&event)) {
            events_this_frame++;
            if (events_this_frame > 200) break;
            if (event.type == SDL_QUIT) running = false;

            if (state == APP_STATE_READER) {
                int touch_x = -1, touch_y = -1;
                bool is_down = false, is_move = false, is_up = false;
                SDL_FingerID finger_id = -1;

                if (event.type == SDL_FINGERDOWN) {
                    touch_x = (int)(event.tfinger.x * SCREEN_W);
                    touch_y = (int)(event.tfinger.y * SCREEN_H);
                    is_down = true;
                    finger_id = event.tfinger.fingerId;
                } else if (event.type == SDL_FINGERMOTION) {
                    touch_x = (int)(event.tfinger.x * SCREEN_W);
                    touch_y = (int)(event.tfinger.y * SCREEN_H);
                    is_move = true;
                    finger_id = event.tfinger.fingerId;
                } else if (event.type == SDL_FINGERUP) {
                    is_up = true;
                    finger_id = event.tfinger.fingerId;
                } else if (event.type == SDL_MOUSEBUTTONDOWN && event.button.button == SDL_BUTTON_LEFT) {
                    touch_x = event.button.x;
                    touch_y = event.button.y;
                    is_down = true;
                    finger_id = -100;
                } else if (event.type == SDL_MOUSEMOTION) {
                    touch_x = event.motion.x;
                    touch_y = event.motion.y;
                    is_move = true;
                    finger_id = -100;
                } else if (event.type == SDL_MOUSEBUTTONUP && event.button.button == SDL_BUTTON_LEFT) {
                    is_up = true;
                    finger_id = -100;
                }

                // En mode tourné, les coordonnées tactiles physiques (écran
                // fixe, toujours en paysage) doivent être converties vers le
                // repère du canevas portrait avant toute utilisation.
                // Transformation dérivée pour une rotation d'affichage à -90°
                // (rotation physique horaire de la console pour lire à l'endroit).
                if (rotated && touch_x >= 0) {
                    int raw_x = touch_x, raw_y = touch_y;
                    touch_x = CANVAS_W - raw_y;
                    touch_y = raw_x;
                }

                int cur_rw = rotated ? CANVAS_W : SCREEN_W;
                int cur_rh = rotated ? CANVAS_H : SCREEN_H;
                int mode_button_y_now = MODE_BUTTON_Y(cur_rh);
                int bar_top_y_now = BAR_TOP_Y(cur_rh);

                bool was_bar_visible = bar_visible;
                bool hit_mode_button = was_bar_visible && is_down
                                     && touch_x >= MODE_BUTTON_X && touch_x <= MODE_BUTTON_X + MODE_BUTTON_W
                                     && touch_y >= mode_button_y_now && touch_y <= mode_button_y_now + MODE_BUTTON_H;

                // Toucher la barre de progression (pour la faire glisser) ne doit
                // pas la cacher ; tout autre appui la masque.
                bool touching_bar = was_bar_visible && is_down
                                 && read_mode == READ_MODE_PAGE
                                 && ar.page_count > 0
                                 && touch_y >= bar_top_y_now;
                if (is_down && !hit_mode_button && !touching_bar) {
                    bar_visible = false;
                }

                if (hit_mode_button) {
                    if (read_mode == READ_MODE_PAGE) {
                        read_mode = READ_MODE_STRIP;
                        zoom = ZOOM_MIN;
                        pan_x = 0.0f;
                        strip_reset(renderer, &ar, cur_rw);
                        pan_y = 0.0f;
                        load_current_page(renderer, &ar, &page_tex);
                    }
                } else if (read_mode == READ_MODE_PAGE) {
                    if (is_down && was_bar_visible && touch_y >= bar_top_y_now && ar.page_count > 0) {
                        bar_dragging = true;
                        drag_target_page = page_from_bar_x(touch_x, ar.page_count, cur_rw);
                    } else if (is_move && bar_dragging && ar.page_count > 0) {
                        drag_target_page = page_from_bar_x(touch_x, ar.page_count, cur_rw);
                    } else if (is_up && bar_dragging) {
                        bar_dragging = false;
                        if (drag_target_page != ar.current_page) {
                            end_prompt = false;
                            ar.current_page = drag_target_page;
                            zoom = ZOOM_MIN;
                            pan_x = 0.0f;
                            pan_y = 0.0f;
                            load_current_page(renderer, &ar, &page_tex);
                            save_current_progress(&ar);
                        }
                    } else if (is_down && touch_y < bar_top_y_now) {
                        if (swipe_finger_id == -1 && pinch_finger2_id == -1) {
                            swipe_finger_id = finger_id;
                            swipe_start_x = touch_x;
                            swipe_start_y = touch_y;
                            swipe_last_x = touch_x;
                            swipe_last_y = touch_y;
                            swipe_active = true;
                        } else if (swipe_finger_id != -1 && finger_id != swipe_finger_id && pinch_finger2_id == -1) {
                            pinch_finger2_id = finger_id;
                            pinch_x1 = swipe_last_x;
                            pinch_y1 = swipe_last_y;
                            pinch_x2 = touch_x;
                            pinch_y2 = touch_y;
                            pinch_last_distance = touch_distance(pinch_x1, pinch_y1, pinch_x2, pinch_y2);
                            pinching = true;
                            swipe_active = false;
                        }
                    } else if (is_move) {
                        if (pinching && finger_id == swipe_finger_id) {
                            pinch_x1 = touch_x; pinch_y1 = touch_y;
                        } else if (pinching && finger_id == pinch_finger2_id) {
                            pinch_x2 = touch_x; pinch_y2 = touch_y;
                        } else if (swipe_active && finger_id == swipe_finger_id) {
                            swipe_last_x = touch_x;
                            swipe_last_y = touch_y;
                        }

                        if (pinching) {
                            float current_distance = touch_distance(pinch_x1, pinch_y1, pinch_x2, pinch_y2);
                            float delta = current_distance - pinch_last_distance;
                            zoom += delta * PINCH_ZOOM_SCALE;
                            float min_zoom = min_zoom_for_texture(page_tex, cur_rw, cur_rh);
                            if (zoom < min_zoom) zoom = min_zoom;
                            if (zoom > ZOOM_MAX) zoom = ZOOM_MAX;
                            pinch_last_distance = current_distance;
                        }
                    } else if (is_up) {
                        if (pinching && (finger_id == swipe_finger_id || finger_id == pinch_finger2_id)) {
                            pinching = false;
                            swipe_finger_id = -1;
                            pinch_finger2_id = -1;
                            swipe_active = false;
                        } else if (swipe_active && finger_id == swipe_finger_id) {
                            int delta_x = swipe_last_x - swipe_start_x;
                            int delta_y = swipe_last_y - swipe_start_y;
                            if (abs(delta_x) > SWIPE_THRESHOLD_PX && abs(delta_x) > abs(delta_y)) {
                                if (delta_x < 0 && ar.current_page >= ar.page_count - 1) {
                                    end_prompt = true;
                                } else if (delta_x < 0 && ar.current_page < ar.page_count - 1) {
                                    end_prompt = false;
                                    ar_next_page(&ar);
                                    zoom = ZOOM_MIN; pan_x = 0.0f; pan_y = 0.0f;
                                    load_current_page(renderer, &ar, &page_tex);
                                    save_current_progress(&ar);
                                } else if (delta_x > 0 && ar.current_page > 0) {
                                    end_prompt = false;
                                    ar_prev_page(&ar);
                                    zoom = ZOOM_MIN; pan_x = 0.0f; pan_y = 0.0f;
                                    load_current_page(renderer, &ar, &page_tex);
                                    save_current_progress(&ar);
                                }
                            }
                            swipe_finger_id = -1;
                            swipe_active = false;
                        }
                    }
                } else {
                    if (is_down) {
                        strip_touch_dragging = true;
                        strip_last_touch_y = touch_y;
                    } else if (is_move && strip_touch_dragging) {
                        int delta = strip_last_touch_y - touch_y;
                        strip_apply_scroll(renderer, &ar, (float)delta);
                        strip_last_touch_y = touch_y;
                    } else if (is_up && strip_touch_dragging) {
                        strip_touch_dragging = false;
                        save_current_progress(&ar);
                    }
                }
            }
        }

        bool up = false, down = false, left = false, right = false;
        bool a = false, b = false, plus = false, l = false, r = false, r3 = false, y_btn = false, x_btn = false;
        bool minus_btn = false;
        int right_y = 0, left_x = 0, left_y = 0, right_x = 0;
        if (pad) {
            up    = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_UP)
                 || SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY) < -16000;
            down  = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN)
                 || SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY) > 16000;
            left  = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT)
                 || SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX) < -16000;
            right = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)
                 || SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX) > 16000;
            a    = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_B);
            b    = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_A);
            plus = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_START);
            l    = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
            r    = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
            r3   = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_RIGHTSTICK);
            y_btn = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_X);
            x_btn = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_Y);
            minus_btn = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_BACK);

            right_y = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_RIGHTY);
            right_x = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_RIGHTX);
            left_x  = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX);
            left_y  = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
        }

        if (state == APP_STATE_BROWSER) {
            bool at_root = fb_is_at_root(&fb);

            if (at_root) {
                int total = fb.entry_count;
                int row = fb.selected / GRID_COLS;
                int col = fb.selected % GRID_COLS;
                int total_rows = (total + GRID_COLS - 1) / GRID_COLS;

                if (up && !prev_up && row > 0) {
                    fb.selected -= GRID_COLS;
                }
                if (down && !prev_down && row < total_rows - 1) {
                    int candidate = fb.selected + GRID_COLS;
                    fb.selected = (candidate < total) ? candidate : total - 1;
                }
                if (left && !prev_left && col > 0) {
                    fb.selected -= 1;
                }
                if (right && !prev_right && col < GRID_COLS - 1 && fb.selected + 1 < total) {
                    fb.selected += 1;
                }
            } else {
                // Premier appui : déplacement immédiat. Maintien prolongé :
                // pause courte puis défilement rapide tant que c'est maintenu.
                if (up) {
                    detail_up_hold++;
                } else {
                    detail_up_hold = 0;
                }
                if (down) {
                    detail_down_hold++;
                } else {
                    detail_down_hold = 0;
                }

                bool up_repeat = detail_up_hold > DETAIL_REPEAT_DELAY_FRAMES
                               && (detail_up_hold - DETAIL_REPEAT_DELAY_FRAMES) % DETAIL_REPEAT_INTERVAL_FRAMES == 0;
                bool down_repeat = detail_down_hold > DETAIL_REPEAT_DELAY_FRAMES
                                 && (detail_down_hold - DETAIL_REPEAT_DELAY_FRAMES) % DETAIL_REPEAT_INTERVAL_FRAMES == 0;

                if ((up && !prev_up) || up_repeat)     fb_move_selection(&fb, -1);
                if ((down && !prev_down) || down_repeat) fb_move_selection(&fb, 1);
            }

            if (a && !prev_a) {
                if (fb_selected_is_dir(&fb)) {
                    // La progression de cette œuvre peut changer : on refera son comptage au retour.
                    if (at_root) invalidate_count_cache(fb.entries[fb.selected].name);
                    if (fb_enter_selected(&fb)) {
                        on_directory_changed(&fb);
                        select_in_progress_entry(&fb);
                    }
                } else {
                    char full_path[FB_MAX_PATH];
                    if (fb_get_selected_path(&fb, full_path, sizeof(full_path))) {
                        if (ar_open(&ar, full_path)) {
                            zoom = ZOOM_MIN;
                            pan_x = 0.0f;
                            pan_y = 0.0f;
                            read_mode = READ_MODE_PAGE;
                            strip_clear_all();
                            bar_visible = true;
                            end_prompt = false;
                            swipe_finger_id = -1;
                            swipe_active = false;
                            pinch_finger2_id = -1;
                            pinching = false;

                            int saved_page, saved_total;
                            if (progress_load(ar.archive_path, &saved_page, &saved_total)
                                && saved_page >= 0 && saved_page < ar.page_count) {
                                ar.current_page = saved_page;
                            }

                            load_current_page(renderer, &ar, &page_tex);
                            save_current_progress(&ar);
                            state = APP_STATE_READER;
                        } else {
                            printf("Impossible d'ouvrir l'archive: %s\n", full_path);
                            char msg[160];
                            snprintf(msg, sizeof(msg), "Impossible d'ouvrir \"%s\" (fichier corrompu ou format non supporté)",
                                     fb.entries[fb.selected].name);
                            show_error_message(msg);
                        }
                    }
                }
            }

            // X : marquer / démarquer le chapitre sélectionné comme lu (vue d'un dossier).
            if (!at_root && x_btn && !prev_x_btn && fb.entry_count > 0 && !fb_selected_is_dir(&fb)) {
                char full_path[FB_MAX_PATH];
                if (fb_get_selected_path(&fb, full_path, sizeof(full_path))) {
                    int p = 0, t = 0;
                    bool has = progress_load(full_path, &p, &t) && t > 0;
                    bool is_done = has && p >= t - 1;
                    if (is_done) {
                        progress_clear(full_path);
                    } else {
                        if (has) progress_save(full_path, t - 1, t);
                        else progress_save(full_path, 0, 1);
                    }
                    refresh_entry_labels(&fb);
                    if (!is_done) fb_move_selection(&fb, 1); // enchaîne sur le chapitre suivant
                }
            }

            if (minus_btn && !prev_minus) {
                state = APP_STATE_SETTINGS;
                settings_sel = 0;
            }

            // L / R : saute au premier / dernier chapitre de la liste d'une œuvre.
            if (!at_root && fb.entry_count > 0) {
                if (r && !prev_r) fb.selected = fb.entry_count - 1;
                if (l && !prev_l) fb.selected = 0;
            }

            // X : épingler / désépingler l'œuvre sélectionnée (bibliothèque).
            if (at_root && x_btn && !prev_x_btn && fb.entry_count > 0) {
                char pinned_name[FB_MAX_NAME];
                snprintf(pinned_name, sizeof(pinned_name), "%s", fb.entries[fb.selected].name);
                pins_toggle(pinned_name);
                rescan_library(&fb);
                for (int i = 0; i < fb.entry_count; i++) {
                    if (strcmp(fb.entries[i].name, pinned_name) == 0) { fb.selected = i; break; }
                }
            }

            // Y : rechercher une œuvre par titre (bibliothèque uniquement).
            if (at_root && y_btn && !prev_y_btn) {
                if (prompt_search()) {
                    rescan_library(&fb);
                } else {
                    show_error_message(UI->search_unavailable);
                }
            }

            if (b && !prev_b) {
                if (at_root && g_search_query[0] != '\0') {
                    g_search_query[0] = '\0';
                    rescan_library(&fb);
                } else if (fb_go_parent(&fb)) {
                    on_directory_changed(&fb);
                }
            }

        } else if (state == APP_STATE_SETTINGS) {
            if (up && !prev_up && settings_sel > 0) settings_sel--;
            if (down && !prev_down && settings_sel < SETTINGS_ITEM_COUNT - 1) settings_sel++;

            if (settings_sel == 1) {
                bool changed = false;
                if (left && !prev_left && g_warm_level > 0) { g_warm_level--; changed = true; }
                if (right && !prev_right && g_warm_level < WARM_LEVELS - 1) { g_warm_level++; changed = true; }
                if (a && !prev_a) { g_warm_level = (g_warm_level + 1) % WARM_LEVELS; changed = true; }
                if (changed) config_save_warm_filter(g_warm_level);
            }

            if (settings_sel == 0 && a && !prev_a) {
                char new_dir[FB_MAX_PATH];
                if (run_folder_picker(renderer, pad, new_dir, sizeof(new_dir), true)) {
                    if (fb_init(&fb, new_dir)) {
                        strncpy(comics_dir, new_dir, sizeof(comics_dir) - 1);
                        comics_dir[sizeof(comics_dir) - 1] = '\0';
                        config_save_comics_dir(comics_dir);
                        g_search_query[0] = '\0';
                        invalidate_count_cache(NULL);
                        g_counts_dirty = true;
                        clear_thumbnail_cache();
                    } else {
                        show_error_message("Impossible d'ouvrir ce dossier");
                        fb_init(&fb, comics_dir);
                    }
                    on_directory_changed(&fb);
                }
            }

            if (settings_sel == 2) {
                bool toggle = (a && !prev_a) || (left && !prev_left) || (right && !prev_right);
                if (toggle) {
                    g_double_auto = !g_double_auto;
                    config_save_double_pages(g_double_auto);
                }
            }

            if (settings_sel == 3) {
                bool changed = false;
                if (left && !prev_left && g_scroll_speed > 0) { g_scroll_speed--; changed = true; }
                if (right && !prev_right && g_scroll_speed < SCROLL_SPEED_LEVELS - 1) { g_scroll_speed++; changed = true; }
                if (a && !prev_a) { g_scroll_speed = (g_scroll_speed + 1) % SCROLL_SPEED_LEVELS; changed = true; }
                if (changed) config_save_scroll_speed(g_scroll_speed);
            }

            if (settings_sel == 4 && a && !prev_a) {
                state = APP_STATE_CONTROLS;
            }

            if (b && !prev_b) {
                state = APP_STATE_BROWSER;
            }
        } else if (state == APP_STATE_CONTROLS) {
            if (b && !prev_b) {
                state = APP_STATE_SETTINGS;
            }
        } else {
            if (y_btn && !prev_y_btn) {
                end_prompt = false;
                if (read_mode == READ_MODE_PAGE) {
                    read_mode = READ_MODE_STRIP;
                    zoom = ZOOM_MIN;
                    pan_x = 0.0f;
                    strip_reset(renderer, &ar, rotated ? CANVAS_W : SCREEN_W);
                } else {
                    read_mode = READ_MODE_PAGE;
                    zoom = ZOOM_MIN;
                    pan_x = 0.0f;
                    pan_y = 0.0f;
                    load_current_page(renderer, &ar, &page_tex);
                }
            }

            if (x_btn && !prev_x_btn) {
                bar_visible = !bar_visible;
            }

            // Bascule paysage/portrait (touche "-"). Rotation physique dans le
            // sens horaire attendue : on remappe les sticks en conséquence pour
            // que "monter/descendre/gauche/droite" restent intuitifs une fois
            // la console tournée.
            if (minus_btn && !prev_minus) {
                rotated = !rotated;
                g_view_portrait = rotated;
                if (read_mode == READ_MODE_PAGE && page_tex) {
                    int tw = page_tex->w, th = page_tex->h;
                    bool wide = (th > 0 && (float)tw > (float)th * 1.1f);
                    g_page_rotated = wide && g_double_auto && g_view_portrait && page_tex->n == 1;
                    if (wide) g_fit_pending = true;
                }
                if (read_mode == READ_MODE_STRIP) {
                    // Pas de rechargement : on remet simplement les pages déjà
                    // chargées à l'échelle de la nouvelle largeur.
                    strip_rescale(rotated ? CANVAS_W : SCREEN_W);
                    strip_apply_scroll(renderer, &ar, 0.0f);
                }
            }

            bool prompt_active = end_prompt;
            if (prompt_active) {
                if (l && !prev_l) end_prompt = false;
                if ((a && !prev_a) || (r && !prev_r)) {
                    int next = find_next_chapter(&fb);
                    // Le chapitre terminé est marqué comme lu.
                    if (ar.page_count > 0) progress_save(ar.archive_path, ar.page_count - 1, ar.page_count);
                    end_prompt = false;
                    if (page_tex) { pagetex_destroy(page_tex); page_tex = NULL; }
                    strip_clear_all();
                    ar_close(&ar);

                    bool opened = false;
                    if (next >= 0) {
                        fb.selected = next;
                        char next_path[FB_MAX_PATH];
                        if (fb_get_selected_path(&fb, next_path, sizeof(next_path)) && ar_open(&ar, next_path)) {
                            opened = true;
                            zoom = ZOOM_MIN; pan_x = 0.0f; pan_y = 0.0f;
                            swipe_finger_id = -1; swipe_active = false;
                            pinch_finger2_id = -1; pinching = false;

                            int saved_page, saved_total;
                            if (progress_load(ar.archive_path, &saved_page, &saved_total)
                                && saved_page >= 0 && saved_page < saved_total - 1
                                && saved_page < ar.page_count) {
                                ar.current_page = saved_page;
                            }
                            if (read_mode == READ_MODE_STRIP) {
                                strip_reset(renderer, &ar, rotated ? CANVAS_W : SCREEN_W);
                            } else {
                                load_current_page(renderer, &ar, &page_tex);
                            }
                            save_current_progress(&ar);
                        } else {
                            char msg[160];
                            snprintf(msg, sizeof(msg), "Impossible d'ouvrir \"%s\" (fichier corrompu ou format non supporté)",
                                     fb.entries[next].name);
                            show_error_message(msg);
                        }
                    }
                    if (!opened) {
                        state = APP_STATE_BROWSER;
                        refresh_entry_labels(&fb);
                    }
                    prev_a = a; prev_b = b; prev_l = l; prev_r = r; prev_y_btn = y_btn;
                    prev_x_btn = x_btn; prev_minus = minus_btn;
                    prev_up = up; prev_down = down; prev_left = left; prev_right = right;
                    prev_plus = plus; prev_r3 = r3;
                    SDL_Delay(1);
                    continue;
                }
            }

            int render_w = rotated ? CANVAS_W : SCREEN_W;
            int render_h = rotated ? CANVAS_H : SCREEN_H;

            // A : pivote la page courante de 90° (pour lire une double page en
            // tournant la console) ; on ré-ajuste alors le zoom à la page entière.
            if (a && !prev_a && !prompt_active && read_mode == READ_MODE_PAGE && page_tex && page_tex->n == 1) {
                g_page_rotated = !g_page_rotated;
                g_fit_pending = true;
            }

            // Stick gauche : en rotation, l'axe X du stick pilote le
            // vertical (monter/descendre), et l'axe Y (inversé) pilote
            // l'horizontal — cohérent avec une rotation physique horaire.
            int effective_left_y = rotated ? left_x : left_y;
            int effective_left_x = rotated ? -left_y : left_x;
            int effective_right_y = rotated ? right_x : right_y;

            if (read_mode == READ_MODE_PAGE) {
                if (abs(effective_right_y) > STICK_DEADZONE) {
                    float normalized = -effective_right_y / 32768.0f;
                    zoom += normalized * ZOOM_SPEED_PER_FRAME;
                    float min_zoom = min_zoom_for_texture(page_tex, render_w, render_h);
                    if (zoom < min_zoom) zoom = min_zoom;
                    if (zoom > ZOOM_MAX) zoom = ZOOM_MAX;
                }

                if (abs(effective_left_x) > STICK_DEADZONE) {
                    pan_x += (effective_left_x / 32768.0f) * PAN_SPEED;
                }
                if (abs(effective_left_y) > STICK_DEADZONE) {
                    pan_y -= (effective_left_y / 32768.0f) * PAN_SPEED;
                }

                if (r3 && !prev_r3) {
                    zoom = ZOOM_MIN;
                    pan_x = 0.0f;
                    pan_y = 0.0f;
                }

                if (r && !prev_r && !prompt_active) {
                    if (ar.current_page >= ar.page_count - 1) {
                        end_prompt = true;
                    } else {
                        ar_next_page(&ar);
                        zoom = ZOOM_MIN;
                        pan_x = 0.0f;
                        pan_y = 0.0f;
                        load_current_page(renderer, &ar, &page_tex);
                        save_current_progress(&ar);
                    }
                }
                if (l && !prev_l && !prompt_active) {
                    if (ar.current_page > 0) {
                        ar_prev_page(&ar);
                        zoom = ZOOM_MIN;
                        pan_x = 0.0f;
                        pan_y = 0.0f;
                        load_current_page(renderer, &ar, &page_tex);
                        save_current_progress(&ar);
                    }
                }
            } else {
                if (abs(effective_right_y) > STICK_DEADZONE) {
                    float normalized = -effective_right_y / 32768.0f;
                    zoom += normalized * ZOOM_SPEED_PER_FRAME;
                    if (zoom < STRIP_ZOOM_MIN) zoom = STRIP_ZOOM_MIN;
                    if (zoom > ZOOM_MAX) zoom = ZOOM_MAX;
                }

                if (abs(effective_left_y) > STICK_DEADZONE) {
                    strip_apply_scroll(renderer, &ar, (effective_left_y / 32768.0f) * PAN_SPEED);
                    save_current_progress(&ar);
                }

                if (zoom > ZOOM_MIN && abs(effective_left_x) > STICK_DEADZONE) {
                    pan_x += (effective_left_x / 32768.0f) * PAN_SPEED;
                }

                if (r3 && !prev_r3) {
                    zoom = ZOOM_MIN;
                    pan_x = 0.0f;
                }

                if (r && !prev_r && !prompt_active) {
                    if (strip_at_end()) {
                        end_prompt = true;
                    } else {
                        strip_apply_scroll(renderer, &ar, (float)render_h);
                        save_current_progress(&ar);
                    }
                }
                if (l && !prev_l && !prompt_active) {
                    strip_apply_scroll(renderer, &ar, -(float)render_h);
                    save_current_progress(&ar);
                }
            }

            if (b && !prev_b) {
                end_prompt = false;
                save_current_progress(&ar);
                if (page_tex) {
                    pagetex_destroy(page_tex);
                    page_tex = NULL;
                }
                strip_clear_all();
                ar_close(&ar);
                state = APP_STATE_BROWSER;
                refresh_entry_labels(&fb);
            }
        }

        if (plus && !prev_plus) {
            if (state == APP_STATE_READER) save_current_progress(&ar);
            running = false;
        }

        prev_up = up; prev_down = down; prev_left = left; prev_right = right;
        prev_a = a; prev_b = b; prev_plus = plus; prev_l = l; prev_r = r; prev_r3 = r3;
        prev_y_btn = y_btn;
        prev_x_btn = x_btn;
        prev_minus = minus_btn;

        if (state == APP_STATE_BROWSER) {
            if (fb_is_at_root(&fb)) {
                render_library(renderer, &fb);
            } else {
                render_folder_detail(renderer, &fb);
            }

            if (g_error_frames_left > 0) {
                int msg_w = text_width(g_error_message);
                int box_w = msg_w + 60;
                int box_h = 50;
                int box_x = (SCREEN_W - box_w) / 2;
                int box_y = 30;
                SDL_SetRenderDrawColor(renderer, 130, 30, 30, 235);
                SDL_Rect box = { box_x, box_y, box_w, box_h };
                SDL_RenderFillRect(renderer, &box);
                SDL_Color white = { 255, 255, 255, 255 };
                draw_text(renderer, g_error_message, box_x + 30, box_y + 13, white);
                g_error_frames_left--;
            }
        } else if (state == APP_STATE_SETTINGS) {
            render_settings(renderer, comics_dir, settings_sel);
        } else if (state == APP_STATE_CONTROLS) {
            render_controls(renderer);
        } else {
            // Double page fraîchement affichée (ou pivotée) : zoom ajusté à la
            // page entière, centrée.
            if (g_fit_pending) {
                g_fit_pending = false;
                if (read_mode == READ_MODE_PAGE && page_tex) {
                    zoom = min_zoom_for_texture(page_tex, rotated ? CANVAS_W : SCREEN_W,
                                                rotated ? CANVAS_H : SCREEN_H);
                    pan_x = 0.0f;
                    pan_y = 0.0f;
                }
            }
            if (rotated && canvas_tex) {
                SDL_SetRenderTarget(renderer, canvas_tex);
                if (read_mode == READ_MODE_PAGE) {
                    int display_page = bar_dragging ? drag_target_page : ar.current_page;
                    render_reader(renderer, page_tex, display_page, ar.page_count, zoom,
                                   &pan_x, &pan_y, bar_visible, CANVAS_W, CANVAS_H);
                } else {
                    render_reader_strip(renderer, ar.page_count, bar_visible, zoom, &pan_x, CANVAS_W, CANVAS_H);
                }
                if (end_prompt) render_end_prompt(renderer, CANVAS_W, CANVAS_H, find_next_chapter(&fb) >= 0);
                SDL_SetRenderTarget(renderer, NULL);

                SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
                SDL_RenderClear(renderer);

                // Rotation -90° (physique horaire attendue de la console pour
                // lire à l'endroit) : le canevas portrait (720x1280) tourné
                // occupe exactement les 1280x720 de l'écran réel.
                SDL_Rect dst = { (SCREEN_W - CANVAS_W) / 2, (SCREEN_H - CANVAS_H) / 2, CANVAS_W, CANVAS_H };
                SDL_RenderCopyEx(renderer, canvas_tex, NULL, &dst, -90.0, NULL, SDL_FLIP_NONE);
            } else {
                if (read_mode == READ_MODE_PAGE) {
                    int display_page = bar_dragging ? drag_target_page : ar.current_page;
                    render_reader(renderer, page_tex, display_page, ar.page_count, zoom,
                                   &pan_x, &pan_y, bar_visible, SCREEN_W, SCREEN_H);
                } else {
                    render_reader_strip(renderer, ar.page_count, bar_visible, zoom, &pan_x, SCREEN_W, SCREEN_H);
                }
                if (end_prompt) render_end_prompt(renderer, SCREEN_W, SCREEN_H, find_next_chapter(&fb) >= 0);
            }
        }
        apply_warm_filter(renderer);
        SDL_RenderPresent(renderer);
    }

    counts_save_if_needed(comics_dir, true);
    if (page_tex) pagetex_destroy(page_tex);
    if (canvas_tex) SDL_DestroyTexture(canvas_tex);
    strip_clear_all();
    clear_thumbnail_cache();
    if (pad) SDL_GameControllerClose(pad);
    if (g_font) TTF_CloseFont(g_font);
    if (g_font_title) TTF_CloseFont(g_font_title);
    IMG_Quit();
    TTF_Quit();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    plExit();

    return 0;
}
