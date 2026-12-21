#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Skyrim Special Edition : le contenu des saves (.ess) est le même sur PC et sur Switch, mais les
// noms de fichiers diffèrent.
//
//   PC     Save1_1A8737FD_0_51756176697573_Whiterun_042430_20261220133722_5_1.ess
//   Switch 20261220133722_Save1_1A8737FD_0_51756176697573_536B7972.sav0   (59 caractères au plus
//          + 20261220133722__01.02.37_1_1.sav1                              avant l'extension ; le reste du
//                                                                           nom est reporté dans un .sav1 vide)
//
// Les deux se ramènent à un nom canonique, identique des deux côtés, qui sert de clé d'appariement :
//   Save1_1A8737FD_0_51756176697573_20261220133722_5.ess
//   (type+numéro, ID, 0, nom du personnage en hexa, date/heure, niveau)

#define SKY_CANON_MAX 160

// PC : dernier élément d'un chemin Steam Cloud -> nom canonique. false si ce n'est pas une save.
bool sky_canon_from_pc(const char *name, char *out, size_t out_len);

// Switch : nom du .sav0 (sans dossier) et du .sav1 associé (NULL s'il n'y en a pas) -> nom canonique.
bool sky_canon_from_switch(const char *sav0, const char *sav1, char *out, size_t out_len);

// Date/heure "AAAAMMJJhhmmss" d'un nom canonique (15 octets).
bool sky_canon_stamp(const char *canon, char out[15]);

// Libellé lisible : "Quavius - Autosave2 - lvl 5 - 2026-12-20 13:37"
void sky_label(const char *canon, char *out, size_t out_len);

// Nom PC à utiliser pour une save qui n'existe pas encore côté Steam.
bool sky_pc_name(const char *canon, char *out, size_t out_len);

// En-tête d'une save .ess : lieu (ex. "Whiterun") et temps de jeu (ex. "004.24.30").
bool sky_read_header(const uint8_t *data, size_t len, char *loc, size_t loc_len, char *play, size_t play_len);

// Noms Switch (.sav0 et .sav1) d'une save, à partir du nom canonique et de son en-tête.
bool sky_switch_names(const char *canon, const char *loc, const char *play, char *sav0, char *sav1, size_t len);
