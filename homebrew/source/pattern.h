#pragma once

#include <stdbool.h>
#include <stddef.h>

// Motifs de chemins des profils de jeu :
//   #   un ou plusieurs chiffres (numéro d'emplacement)
//   *   un ou plusieurs caractères, sans '/' (nom de dossier ou de fichier)
//   **  en fin de motif uniquement : tout le reste du chemin (contenu d'un dossier,
//       synchronisé comme une seule save)
//   {Nom}  variable Steam ({64BitSteamID}, {Steam3AccountID}) : correspond à n'importe quel
//       nom (sans '/'), sans être capturée. La valeur trouvée est réutilisée à l'écriture ;
//       à défaut, celle du compte connecté (pattern_set_variable).
// Une racine Steam en tête ("%GameInstall%", "%WinAppDataLocal%"...) est comparée sans tenir
// compte des majuscules : les règles publiques Steam ne les écrivent pas toujours comme les
// noms de fichiers du cloud. Celle du texte est retenue et réutilisée à l'écriture.
// Les jokers sont « capturés » dans l'ordre : le même ordre côté Steam et côté Switch
// permet d'associer les fichiers des deux côtés.

#define PATTERN_MAX_CAPS 4
#define PATTERN_CAP_LEN 160

typedef struct {
    int ncaps;
    char caps[PATTERN_MAX_CAPS][PATTERN_CAP_LEN];
    char kinds[PATTERN_MAX_CAPS];   // '#' ou '*'
    char rest[256];                 // partie capturée par "**" (vide sinon)
    char var[32];                   // valeur trouvée pour une variable {Nom} (vide sinon)
    char root[40];                  // racine Steam "%Nom%" telle qu'écrite dans le texte (vide sinon)
} PatternMatch;

// Valeur par défaut d'une variable {Nom}, utilisée à l'écriture quand aucune n'a été trouvée
void pattern_set_variable(const char *name, const char *value);

bool pattern_match(const char *pattern, const char *text, PatternMatch *m);

// Remplace les jokers par les captures (et "**" par `rest`). false si le résultat ne tient pas.
bool pattern_expand(const char *pattern, const PatternMatch *m, const char *rest, char *out, size_t out_len);

// Nombre de jokers capturants (# et *) et présence d'un "**" final
int pattern_count_caps(const char *pattern, bool *has_rest);
