#pragma once

#include <stdbool.h>
#include <stddef.h>

// Charge le chemin du dossier comics choisi par l'utilisateur (sauvegardé lors
// d'un lancement précédent). Retourne false si aucune configuration n'existe
// encore (premier lancement).
bool config_load_comics_dir(char *out, size_t out_size);

// Sauvegarde le chemin choisi, pour ne plus jamais redemander à l'utilisateur.
bool config_save_comics_dir(const char *path);

// Niveau du filtre chaud (0 = désactivé). 0 si rien n'est sauvegardé.
int config_load_warm_filter(void);
bool config_save_warm_filter(int level);

// Rotation automatique des doubles pages en mode portrait (activée par défaut).
bool config_load_double_pages(void);
bool config_save_double_pages(bool enabled);

// Vitesse de défilement au stick (niveau 0..5, 2 par défaut).
int config_load_scroll_speed(void);
bool config_save_scroll_speed(int level);
