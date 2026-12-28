/*
 * ============================================================
 *  CONTRÔLEUR PORTE DE GARAGE v3.5
 *  ESP8266 D1 Mini Pro
 * ============================================================
 *  CHANGEMENTS v3.5 (par rapport à v3.4) :
 *   - Détection présence multi-réseaux via API Freebox
 *     (/lan/browser/pub/) en plus du ping IP existant.
 *     Fonctionne même si le téléphone change de point d'accès
 *     WiFi (utile avec plusieurs SSID/routeurs à la maison).
 *   - Appairage Freebox en un clic depuis la page Paramètres
 *     (bouton "Appairer avec la Freebox" -> route /fbx_pair).
 *   - Repli automatique sur le ping IP si l'API Freebox est
 *     indisponible ou pas configurée (aucune régression).
 * ============================================================
 *  CHANGEMENTS v3.4 (par rapport à v3.2) :
 *   - setup() : la "config forcée" qui se réinjectait à CHAQUE
 *     démarrage est supprimée. L'ESP charge maintenant la config
 *     depuis LittleFS (loadConfig). Si absente/invalide → mode AP.
 *     => Corrige : le nom de porte qui ne se modifiait pas,
 *        et la cause profonde du boot loop.
 *   - updateDoorState() : inversion OPENING/CLOSING corrigée.
 *     En quittant OUVERT -> EN FERMETURE ; en quittant FERMÉ -> EN OUVERTURE.
 *   - Identifiants WiFi/SMS en clair retirés du code (voir bloc
 *     PREMIÈRE MISE EN SERVICE ci-dessous, désactivé par défaut).
 * ============================================================
 *  Fonctionnalités :
 *   - Contact sec temporisé via module relais HL-51 (actif LOW)
 *   - 2 contacts magnétiques (OUVERT / FERMÉ)
 *   - Détection présence par ping des téléphones WiFi
 *   - Alerte SMS Free Mobile si porte ouverte + absent
 *   - SMS sur 2 destinataires (optionnel)
 *   - Portail captif WiFi pour configuration
 *   - Interface Web PWA installable Android/iOS
 *   - Tout configurable hors programme
 *   - OTA mise à jour sans fil
 * ============================================================
 *  Bibliothèques requises :
 *   - ArduinoJson   (Benoit Blanchon) >= 6.x
 *   - Core ESP8266  >= 3.x
 *   - Pinger        (esp8266-ping)
 * ============================================================
 *  Câblage D1 Mini Pro :
 *   D6 (GPIO12) -> IN1 module relais HL-51
 *   D7 (GPIO13) -> contact magnétique OUVERT (+ GND)
 *   D5 (GPIO14) -> contact magnétique FERMÉ  (+ GND)
 *   D4 (GPIO2)  -> LED interne (active LOW)
 *
 *  Module HL-51 : ACTIF LOW
 *   IN1 = HIGH -> relais OUVERT  (repos)
 *   IN1 = LOW  -> relais FERMÉ   (impulsion 500ms)
 * ============================================================
 */

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiUdp.h>
#include <memory>
#include <Pinger.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266mDNS.h>
#include <ArduinoOTA.h>
#include <ESP8266httpUpdate.h>   // v3.7 : mise a jour automatique depuis un depot
#include <DNSServer.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <time.h>                 // synchro horaire NTP (v3.4)
#include <bearssl/bearssl.h>      // HMAC-SHA1 pour auth Freebox (v3.5)

// ============================================================
//  BROCHES
// ============================================================
// Definitions de secours pour compatibilite avec "Generic ESP8266 Module"
// (ces alias D0-D8 sont normalement fournis par la definition de carte
// "LOLIN(WEMOS) D1 mini Pro", mais pas par une carte generique - utile
// si la puce flash reelle (souvent 4 Mo sur certains clones) impose de
// choisir une carte generique pour regler manuellement la taille flash).
#ifndef D4
#define D4 2
#endif
#ifndef D5
#define D5 14
#endif
#ifndef D6
#define D6 12
#endif
#ifndef D7
#define D7 13
#endif

#define PIN_RELAY        D6   // GPIO12 -> module HL-51 IN1
#define PIN_SENSOR_OPEN  D7   // GPIO13 -> contact OUVERT
#define PIN_SENSOR_CLSD  D5   // GPIO14 -> contact FERMÉ
#define PIN_LED          D4   // GPIO2  -> LED interne

// ============================================================
//  PARAMÈTRES
// ============================================================
#define RELAY_PULSE_MS    500     // durée impulsion (ms)
#define DEBOUNCE_MS        50     // anti-rebond capteurs (ms)
#define PING_INTERVAL_MS  30000   // ping téléphones toutes les 30s
#define AP_SSID          "GarageDoor-Setup"
#define AP_PASS          "garage123"
#define CONFIG_FILE      "/config.json"
#define HOSTNAME         "garage-door"
// --- NTP / heure (v3.4) ---
#define NTP_SERVER1      "pool.ntp.org"
#define NTP_SERVER2      "fr.pool.ntp.org"
// Fuseau Europe/Paris avec passage ete/hiver automatique (TZ POSIX)
#define TZ_PARIS         "CET-1CEST,M3.5.0,M10.5.0/3"

// ============================================================
//  CONFIGURATION (stockée LittleFS — hors programme)
// ============================================================
struct Config {
  char wifi_ssid[64]  = "";
  char wifi_pass[64]  = "";
  char nom_porte[32]  = "Garage";
  char web_user[32]   = "admin";
  char web_pass[32]   = "admin";
  char ota_pass[32]   = "ota_garage";
  char tel1_ip[16]    = "";
  char tel2_ip[16]    = "";
  char sms1_user[16]  = "";
  char sms1_token[32] = "";
  char sms2_user[16]  = "";
  char sms2_token[32] = "";
  int  delai_alerte   = 5;
  // --- Détection présence via API Freebox (v3.5) ---
  bool fbx_active         = false;   // detection Freebox activee ?
  char fbx_app_token[88]  = "";      // token obtenu via appairage /fbx_pair
  char tel1_mac[100]      = "";      // plusieurs MAC separees par virgule (multi-reseaux)
  char tel2_mac[100]      = "";
  // --- Alerte quotidienne a heure fixe (v3.4) ---
  bool alerte_h_active = false;        // alerte heure fixe activee ?
  int  alerte_h_heure  = 22;           // heure du controle (0-23)
  int  alerte_h_minute = 0;            // minute du controle (0-59)
  char alerte_h_msg[96] = "Rappel : la porte de garage est encore ouverte ce soir.";

  // --- Fermeture automatique de securite (v3.5) ---
  // Optionnel, desactive par defaut : si la porte reste ouverte apres
  // l'envoi du SMS d'alerte, et que personne n'est detecte a la
  // maison, force la fermeture au bout d'un delai, UNIQUEMENT durant
  // une plage horaire nocturne configurable (limite le risque
  // physique de fermer sur un obstacle/vehicule/personne).
  bool fermeture_auto_active     = false;
  int  fermeture_auto_delai_min  = 20;   // minutes apres le SMS avant fermeture forcee
  int  fermeture_auto_heure_debut = 22;  // debut de la plage nocturne (0-23)
  int  fermeture_auto_heure_fin   = 6;   // fin de la plage nocturne (0-23)
  bool fermeture_auto_ignorer_presence = false;  // v3.5 : ferme meme si quelqu'un est present (garage non visible depuis la maison)
  char ntfy_topic[64] = "";   // v3.6 : si renseigne -> notifications ntfy.sh a la place des SMS Free Mobile
  bool maj_auto = false;      // v3.7 : verification/installation automatique des mises a jour (la nuit)
};

Config cfg;

// ============================================================
//  ÉTATS
// ============================================================
enum DoorState {
  DOOR_OPEN, DOOR_CLOSED, DOOR_OPENING, DOOR_CLOSING, DOOR_UNKNOWN
};

DoorState doorState = DOOR_UNKNOWN;

bool relayActive         = false;
unsigned long relayStart = 0;

bool sensorOpen = false, lastRawOpen = false;
bool sensorClsd = false, lastRawClsd = false;
unsigned long debOpen = 0, debClsd = 0;

bool alerteSent              = false;
unsigned long porteOuvreDepuis = 0;
unsigned long alerteEnvoyeeAt   = 0;   // v3.5 : horodatage de l'envoi du SMS d'alerte
bool fermetureAutoDeclenchee    = false; // v3.5 : evite de redeclencher plusieurs fois

// Garde-fou alerte heure fixe : memorise le jour (1-366) du dernier
// envoi pour n'alerter qu'UNE fois par jour. -1 = jamais envoye.
int alerteHeureDernierJour = -1;
bool ntpSync = false;            // l'heure NTP est-elle synchronisee ?

bool tel1Present        = false;
bool tel2Present        = false;
bool quelquUnPresent    = false;
unsigned long lastPing  = 0;

bool apMode = false;

// --- Watchdog WiFi (v3.5) ---
// Si la connexion WiFi reste coupee trop longtemps (coupure reseau,
// box qui redemarre la nuit, etc.), on tente d'abord une reconnexion,
// puis en dernier recours un redemarrage complet de l'ESP. Sans cela,
// l'ESP reste bloque indefiniment en LED-clignotante apres une coupure,
// meme une fois le reseau revenu.
#define WIFI_RECONNECT_DELAY_MS   (60UL  * 1000UL)         // 1 min  -> tentative de reconnexion
#define WIFI_RESTART_DELAY_MS     (5UL   * 60UL * 1000UL)  // 5 min  -> redemarrage complet
unsigned long wifiDisconnectedSince = 0;
#define AP_RETRY_MS (3UL * 60UL * 1000UL)   // 3 min en mode AP sans client -> retente le WiFi

// --- Mise a jour automatique du firmware (v3.7) ---
// Le boitier lit MAJ_URL + "version.txt" (un entier). Si ce nombre est
// superieur a FW_VERSION, il telecharge MAJ_URL + "firmware.bin", l'installe
// et redemarre. A chaque nouvelle version publiee : augmenter FW_VERSION ici,
// exporter le binaire, puis mettre le meme nombre dans version.txt.
#define FW_VERSION      38            // numero de build (entier) : 37 = v3.7
#define FW_VERSION_STR  "3.8"
#define MAJ_URL   "https://raw.githubusercontent.com/evrarddominique/Maj_PorteDeGarage/main/"  // <-- A MODIFIER (garder le "/" final)
#define MAJ_HEURE 3                   // verification automatique vers 3 h du matin
String majStatut = "Jamais verifiee";
volatile bool demandeMaj = false;
int majDernierJour = -1;
bool wifiReconnectTried             = false;

// --- Sauvegarde differee (v3.4) ---
// L'ecriture LittleFS ne doit PAS se faire pendant le traitement
// d'une requete HTTP (conflit de contexte -> echec d'ecriture +
// crash rst cause:2). On leve un drapeau dans la route, et la loop()
// fait l'ecriture hors contexte web, puis redemarre si demande.
volatile bool demandeSauvegarde = false;
volatile bool demandeRestart    = false;
volatile bool demandeReset      = false;   // effacement config
unsigned long demandeInstant     = 0;

// ============================================================
//  OBJETS
// ============================================================
ESP8266WebServer server(80);
DNSServer        dnsServer;

// ============================================================
//  CONFIG LittleFS
// ============================================================
bool loadConfig() {
  if (!LittleFS.exists(CONFIG_FILE)) {
    Serial.println("[CFG-DIAG] Fichier config absent");
    return false;
  }
  File f = LittleFS.open(CONFIG_FILE, "r");
  if (!f) {
    Serial.println("[CFG-DIAG] Ouverture du fichier config impossible");
    return false;
  }
  size_t fileSize = f.size();
  Serial.printf("[CFG-DIAG] Fichier config trouve : %u octets\n", (unsigned)fileSize);
  StaticJsonDocument<2048> doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) {
    Serial.printf("[CFG-DIAG] Erreur JSON : %s\n", err.c_str());
    return false;
  }
  // v3.5 : les valeurs par defaut ci-dessous ne servent QUE si la cle
  // correspondante est absente du fichier JSON (comportement normal
  // d'ArduinoJson : doc["x"] | defaut). Ce ne sont plus des identifiants
  // personnels reels mais des valeurs neutres, pour eviter qu'un fichier
  // de config partiellement corrompu ne fasse basculer silencieusement
  // sur un identifiant reel sans que ca se voie.
  strlcpy(cfg.wifi_ssid,  doc["wifi_ssid"]  | "",           sizeof(cfg.wifi_ssid));
  strlcpy(cfg.wifi_pass,  doc["wifi_pass"]  | "",           sizeof(cfg.wifi_pass));
  strlcpy(cfg.nom_porte,  doc["nom_porte"]  | "Garage_Voiture",     sizeof(cfg.nom_porte));
  strlcpy(cfg.web_user,   doc["web_user"]   | "admin",      sizeof(cfg.web_user));
  strlcpy(cfg.web_pass,   doc["web_pass"]   | "admin",      sizeof(cfg.web_pass));
  strlcpy(cfg.ota_pass,   doc["ota_pass"]   | "ota_garage", sizeof(cfg.ota_pass));
  strlcpy(cfg.tel1_ip,    doc["tel1_ip"]    | "",           sizeof(cfg.tel1_ip));
  strlcpy(cfg.tel2_ip,    doc["tel2_ip"]    | "",           sizeof(cfg.tel2_ip));
  strlcpy(cfg.sms1_user,  doc["sms1_user"]  | "",           sizeof(cfg.sms1_user));
  strlcpy(cfg.sms1_token, doc["sms1_token"] | "",           sizeof(cfg.sms1_token));
  strlcpy(cfg.sms2_user,  doc["sms2_user"]  | "",           sizeof(cfg.sms2_user));
  strlcpy(cfg.sms2_token, doc["sms2_token"] | "",           sizeof(cfg.sms2_token));
  cfg.delai_alerte = doc["delai_alerte"] | 5;
  cfg.fbx_active = doc["fbx_active"] | false;
  strlcpy(cfg.fbx_app_token, doc["fbx_app_token"] | "", sizeof(cfg.fbx_app_token));
  strlcpy(cfg.tel1_mac,      doc["tel1_mac"]      | "", sizeof(cfg.tel1_mac));
  strlcpy(cfg.tel2_mac,      doc["tel2_mac"]      | "", sizeof(cfg.tel2_mac));
  cfg.alerte_h_active = doc["alerte_h_active"] | false;
  cfg.alerte_h_heure  = doc["alerte_h_heure"]  | 22;
  cfg.alerte_h_minute = doc["alerte_h_minute"] | 0;
  strlcpy(cfg.alerte_h_msg, doc["alerte_h_msg"] | "Rappel : la porte de garage est encore ouverte ce soir.", sizeof(cfg.alerte_h_msg));
  cfg.fermeture_auto_active      = doc["fermeture_auto_active"]      | false;
  cfg.fermeture_auto_delai_min   = doc["fermeture_auto_delai_min"]   | 20;
  cfg.fermeture_auto_heure_debut = doc["fermeture_auto_heure_debut"] | 22;
  cfg.fermeture_auto_heure_fin   = doc["fermeture_auto_heure_fin"]   | 6;
  cfg.fermeture_auto_ignorer_presence = doc["fermeture_auto_ignorer_presence"] | false;
  strlcpy(cfg.ntfy_topic, doc["ntfy_topic"] | "", sizeof(cfg.ntfy_topic));
  cfg.maj_auto = doc["maj_auto"] | false;
  Serial.printf("[CFG-DIAG] Apres lecture : wifi_ssid='%s' (%u car.)\n",
                cfg.wifi_ssid, (unsigned)strlen(cfg.wifi_ssid));
  return strlen(cfg.wifi_ssid) > 0;
}

void saveConfig() {
  Serial.printf("[FS-DIAG] Avant construction du doc : fbx_app_token=%u car., fbx_active=%d\n",
                (unsigned)strlen(cfg.fbx_app_token), cfg.fbx_active);
  StaticJsonDocument<2048> doc;
  doc["wifi_ssid"]    = cfg.wifi_ssid;
  doc["wifi_pass"]    = cfg.wifi_pass;
  doc["nom_porte"]    = cfg.nom_porte;
  doc["web_user"]     = cfg.web_user;
  doc["web_pass"]     = cfg.web_pass;
  doc["ota_pass"]     = cfg.ota_pass;
  doc["tel1_ip"]      = cfg.tel1_ip;
  doc["tel2_ip"]      = cfg.tel2_ip;
  doc["sms1_user"]    = cfg.sms1_user;
  doc["sms1_token"]   = cfg.sms1_token;
  doc["sms2_user"]    = cfg.sms2_user;
  doc["sms2_token"]   = cfg.sms2_token;
  doc["delai_alerte"] = cfg.delai_alerte;
  doc["fbx_active"]     = cfg.fbx_active;
  doc["fbx_app_token"]  = cfg.fbx_app_token;
  doc["tel1_mac"]       = cfg.tel1_mac;
  doc["tel2_mac"]       = cfg.tel2_mac;
  doc["alerte_h_active"] = cfg.alerte_h_active;
  doc["alerte_h_heure"]  = cfg.alerte_h_heure;
  doc["alerte_h_minute"] = cfg.alerte_h_minute;
  doc["alerte_h_msg"]    = cfg.alerte_h_msg;
  doc["fermeture_auto_active"]      = cfg.fermeture_auto_active;
  doc["fermeture_auto_delai_min"]   = cfg.fermeture_auto_delai_min;
  doc["fermeture_auto_heure_debut"] = cfg.fermeture_auto_heure_debut;
  doc["fermeture_auto_heure_fin"]   = cfg.fermeture_auto_heure_fin;
  doc["fermeture_auto_ignorer_presence"] = cfg.fermeture_auto_ignorer_presence;
  doc["ntfy_topic"] = cfg.ntfy_topic;
  doc["maj_auto"] = cfg.maj_auto;

  Serial.printf("[FS] RAM libre avant sauvegarde : %u octets\n", ESP.getFreeHeap());

  // v3.5 : la sauvegarde peut echouer/se corrompre de facon intermittente
  // et difficile a reproduire (cause exacte non identifiee avec certitude
  // malgre plusieurs tests cibles). Plutot que de faire confiance
  // aveuglement a l'ecriture, on RELIT et on VERIFIE systematiquement,
  // avec plusieurs tentatives en cas d'echec, pour eviter de redemarrer
  // sur une config corrompue/vide sans le savoir.
  const int MAX_ESSAIS = 3;
  for (int essai = 1; essai <= MAX_ESSAIS; essai++) {
    File f = LittleFS.open(CONFIG_FILE, "w");
    if (!f) {
      Serial.printf("[FS] ERREUR : ouverture impossible (essai %d/%d)\n", essai, MAX_ESSAIS);
      delay(200);
      continue;
    }
    size_t n = serializeJson(doc, f);
    f.flush();
    f.close();
    Serial.printf("[FS] Essai %d/%d : %u octets ecrits\n", essai, MAX_ESSAIS, (unsigned)n);

    // v3.5 : verification simple, dans la meme session (le remontage
    // force LittleFS.end()/begin() repete dans cette boucle s'est
    // revele contre-productif pendant qu'un point d'acces WiFi est
    // actif avec du trafic reel - il provoquait plus de corruptions
    // qu'il n'en detectait). Le VRAI remontage de verification se
    // fait une seule fois, juste avant redemarrage (voir loop()).
    File fr = LittleFS.open(CONFIG_FILE, "r");
    if (fr) {
      StaticJsonDocument<2048> verif;
      DeserializationError err = deserializeJson(verif, fr);
      fr.close();
      const char* ssidRelu = verif["wifi_ssid"] | "";
      if (!err && strcmp(ssidRelu, cfg.wifi_ssid) == 0) {
        Serial.printf("[FS] Config sauvegardee ET verifiee (%u octets, essai %d)\n",
                      (unsigned)n, essai);
        return;
      }
      Serial.printf("[FS] ERREUR verification (essai %d) : JSON=%s, ssid_relu='%s' attendu='%s'\n",
                    essai, err ? err.c_str() : "ok", ssidRelu, cfg.wifi_ssid);
    } else {
      Serial.printf("[FS] ERREUR : relecture impossible pour verification (essai %d)\n", essai);
    }
    delay(300);
  }
  Serial.println("[FS] ECHEC DEFINITIF : la config n'a pas pu etre sauvegardee/verifiee !");
}

// ============================================================
//  UTILITAIRES
// ============================================================

// v3.5 : genere un nom mDNS unique a partir de cfg.nom_porte, pour
// eviter que 2 boitiers utilisant le meme firmware ("Voiture" et
// "Maison") ne se disputent le meme nom "garage-door.local" sur le
// reseau (un seul des deux serait alors joignable de facon fiable).
// Minuscules, espaces/accents/caracteres speciaux -> tirets, et
// repli sur HOSTNAME + les 2 derniers octets de la MAC si le nom
// de porte est vide ou ne contient aucun caractere exploitable.
String genererHostname() {
  String h = String(cfg.nom_porte);
  h.toLowerCase();
  String propre = "";
  for (size_t i = 0; i < h.length(); i++) {
    char c = h[i];
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
      propre += c;
    } else if (c == ' ' || c == '_' || c == '-') {
      if (propre.length() > 0 && propre[propre.length()-1] != '-') propre += '-';
    }
    // accents et autres caracteres non-ASCII simplement ignores
  }
  while (propre.length() > 0 && propre[propre.length()-1] == '-') propre.remove(propre.length()-1);

  if (propre.length() == 0) {
    uint8_t mac[6];
    WiFi.macAddress(mac);
    char suffix[6];
    snprintf(suffix, sizeof(suffix), "%02x%02x", mac[4], mac[5]);
    propre = String(HOSTNAME) + "-" + suffix;
  }
  return propre;
}

const char* stateStr(DoorState s) {
  switch(s) {
    case DOOR_OPEN:    return "open";
    case DOOR_CLOSED:  return "closed";
    case DOOR_OPENING: return "opening";
    case DOOR_CLOSING: return "closing";
    default:           return "unknown";
  }
}

void ledOn()     { digitalWrite(PIN_LED, LOW);  }
void ledOff()    { digitalWrite(PIN_LED, HIGH); }
void ledToggle() { digitalWrite(PIN_LED, !digitalRead(PIN_LED)); }

bool checkAuth() {
  if (!server.authenticate(cfg.web_user, cfg.web_pass)) {
    server.requestAuthentication();
    return false;
  }
  return true;
}

// ============================================================
//  RELAIS — Module HL-51 ACTIF LOW
//  HIGH = relais ouvert (repos)
//  LOW  = relais fermé  (impulsion)
// ============================================================
void relayOff() {
  // HL-51 : INPUT + LOW = haute impedance = relais repos
  pinMode(PIN_RELAY, INPUT);
  digitalWrite(PIN_RELAY, LOW);
}

void relayOn() {
  // HL-51 : OUTPUT + HIGH = signal fort = relais actif
  pinMode(PIN_RELAY, OUTPUT);
  digitalWrite(PIN_RELAY, HIGH);
}

void triggerRelay() {
  if (!relayActive) {
    relayOn();
    relayActive = true;
    relayStart  = millis();
    Serial.println("[RELAY] Impulsion declenchee");
  }
}

// ============================================================
//  CAPTEURS + MACHINE A ETATS
// ============================================================
void updateDoorState() {
  bool rO = (digitalRead(PIN_SENSOR_OPEN) == LOW);
  bool rC = (digitalRead(PIN_SENSOR_CLSD) == LOW);
  unsigned long now = millis();

  if (rO != lastRawOpen) { debOpen = now; lastRawOpen = rO; }
  if (now - debOpen > DEBOUNCE_MS) sensorOpen = rO;

  if (rC != lastRawClsd) { debClsd = now; lastRawClsd = rC; }
  if (now - debClsd > DEBOUNCE_MS) sensorClsd = rC;

  DoorState ns;
  if      (sensorOpen && !sensorClsd)  ns = DOOR_OPEN;
  else if (sensorClsd && !sensorOpen)  ns = DOOR_CLOSED;
  else if (!sensorOpen && !sensorClsd) {
    // Les deux capteurs OFF : la porte est entre les deux -> en mouvement.
    // On deduit le sens d'apres l'etat precedent :
    //   - vient de OUVERT  -> elle descend  -> EN FERMETURE
    //   - vient de FERME   -> elle monte    -> EN OUVERTURE
    //   - sinon (boot a mi-course) -> sens inconnu
    if      (doorState == DOOR_OPEN   || doorState == DOOR_CLOSING)  ns = DOOR_CLOSING;
    else if (doorState == DOOR_CLOSED || doorState == DOOR_OPENING)  ns = DOOR_OPENING;
    else ns = DOOR_UNKNOWN;
  }
  else ns = DOOR_UNKNOWN;  // les deux capteurs ON = anomalie de cablage

  // Démarrer le timer dès que la porte quitte l'état FERMÉ
  if (ns != DOOR_CLOSED && doorState == DOOR_CLOSED) {
    porteOuvreDepuis = millis();
    alerteSent = false;
    fermetureAutoDeclenchee = false;
    Serial.println("[PORTE] Porte non fermee — timer alerte demarre");
  }
  // Cas initial au démarrage : si jamais "fermée" connue
  if (ns != DOOR_CLOSED && porteOuvreDepuis == 0) {
    porteOuvreDepuis = millis();
  }
  if (ns == DOOR_CLOSED) {
    alerteSent = false;
    fermetureAutoDeclenchee = false;
    porteOuvreDepuis = 0;
  }

  if (ns != doorState) {
    Serial.printf("[PORTE] Etat : %s -> %s (sensorOpen=%d, sensorClsd=%d)\n",
                  stateStr(doorState), stateStr(ns), sensorOpen, sensorClsd);
  }
  doorState = ns;
}

// ============================================================
//  DÉTECTION PRÉSENCE (ICMP Ping)
// ============================================================
Pinger pinger;
volatile bool pingResult  = false;
volatile bool pingDone    = false;

bool pingIP(const char* ip) {
  if (strlen(ip) == 0) return false;
  IPAddress addr;
  if (!addr.fromString(ip)) return false;

  // 1. Ping ICMP via Pinger
  pingResult = false;
  pingDone   = false;

  pinger.OnReceive([](const PingerResponse& r) {
    if (r.ReceivedResponse) pingResult = true;
    pingDone = true;
    return true;
  });
  pinger.OnEnd([](const PingerResponse& r) {
    pingDone = true;
    return true;
  });

  pinger.Ping(addr, 1, 500);  // 1 essai, timeout 500ms

  unsigned long start = millis();
  while (!pingDone && millis() - start < 1500) {
    delay(10);
  }

  if (pingResult) return true;

  // 2. Repli — essai TCP classique au cas où ICMP est filtré
  WiFiClient client;
  client.setTimeout(600);
  bool ok = client.connect(addr, 80)   ||
            client.connect(addr, 443)  ||
            client.connect(addr, 8080);
  client.stop();
  return ok;
}

void checkPresence() {
  if (millis() - lastPing < PING_INTERVAL_MS) return;
  lastPing = millis();

  bool useFbx = cfg.fbx_active && strlen(cfg.fbx_app_token) > 0 &&
                (strlen(cfg.tel1_mac) > 0 || strlen(cfg.tel2_mac) > 0);

  if (useFbx) {
    bool p1 = false, p2 = false;
    if (fbxCheckPresence(p1, p2)) {
      tel1Present = p1;
      tel2Present = p2;
      Serial.printf("[FBX] Tel1 : %s   Tel2 : %s\n",
                    tel1Present ? "PRESENT" : "absent",
                    tel2Present ? "PRESENT" : "absent");
      quelquUnPresent = tel1Present || tel2Present;
      Serial.printf("[PRESENCE] %s (via Freebox)\n",
                    quelquUnPresent ? "QUELQU'UN" : "ABSENT");
      return;
    }
    Serial.println("[FBX] Requete Freebox indisponible -> repli sur ping IP");
  } else {
    Serial.printf("[FBX] Detection Freebox inactive (fbx_active=%d, token=%d car., mac1=%d car., mac2=%d car.) -> ping\n",
                  cfg.fbx_active, (int)strlen(cfg.fbx_app_token),
                  (int)strlen(cfg.tel1_mac), (int)strlen(cfg.tel2_mac));
  }

  checkPresencePing();
}

void checkPresencePing() {
  tel1Present = false;
  tel2Present = false;

  if (strlen(cfg.tel1_ip) > 0) {
    tel1Present = pingIP(cfg.tel1_ip);
    Serial.printf("[PING] Tel1 (%s) : %s\n",
                  cfg.tel1_ip, tel1Present ? "PRESENT" : "absent");
  }
  if (strlen(cfg.tel2_ip) > 0) {
    tel2Present = pingIP(cfg.tel2_ip);
    Serial.printf("[PING] Tel2 (%s) : %s\n",
                  cfg.tel2_ip, tel2Present ? "PRESENT" : "absent");
  }

  quelquUnPresent = tel1Present || tel2Present;
  if (strlen(cfg.tel1_ip) == 0 && strlen(cfg.tel2_ip) == 0)
    quelquUnPresent = false;

  Serial.printf("[PING] Presence : %s\n",
                quelquUnPresent ? "QUELQU'UN" : "ABSENT");
}

// ============================================================
//  DÉTECTION PRÉSENCE VIA API FREEBOX (v3.5)
//  Interroge /lan/browser/pub/ : fonctionne quel que soit le
//  sous-réseau/point d'accès WiFi auquel le téléphone est
//  connecté (contrairement au ping ICMP local ci-dessus).
//  Doc officielle : https://dev.freebox.fr/sdk/os/
// ============================================================
#define FBX_HOST      "mafreebox.freebox.fr"
#define FBX_APP_ID    "fr.dom.garage"
#define FBX_APP_NAME  "Garage ESP8266"
#define FBX_APP_VER   "1.0"
#define FBX_SESSION_TTL_MS  1500000UL   // ~25 min, on rouvre une session avant expiration

String fbxApiBase      = "/api/v4/";  // mis a jour dynamiquement (voir fbxDiscoverApiBase)
bool   fbxApiBaseKnown = false;
String fbxSessionToken = "";
unsigned long fbxSessionAt = 0;

// --- HMAC-SHA1 (via BearSSL, deja embarque dans le core ESP8266) ---
// password = hmac-sha1(cle = app_token, message = challenge)
String hmacSha1Hex(const char* key, const char* msg) {
  br_hmac_key_context kc;
  br_hmac_key_init(&kc, &br_sha1_vtable, key, strlen(key));
  br_hmac_context hc;
  br_hmac_init(&hc, &kc, 0);   // 0 = sortie complete (20 octets pour SHA1)
  br_hmac_update(&hc, msg, strlen(msg));
  unsigned char out[20];
  br_hmac_out(&hc, out);
  String hex; hex.reserve(41);
  char buf[3];
  for (int i = 0; i < 20; i++) { sprintf(buf, "%02x", out[i]); hex += buf; }
  return hex;
}

bool fbxHttpGet(const String& path, String& payload, const char* authHeader = nullptr) {
  WiFiClient client;
  HTTPClient http;
  String url = "http://" + String(FBX_HOST) + path;
  if (!http.begin(client, url)) return false;
  if (authHeader) http.addHeader("X-Fbx-App-Auth", authHeader);
  int code = http.GET();
  bool ok = (code == 200);
  if (ok) payload = http.getString();
  else Serial.printf("[FBX] GET %s -> HTTP %d\n", path.c_str(), code);
  http.end();
  return ok;
}

bool fbxHttpPost(const String& path, const String& body, String& payload, const char* authHeader = nullptr) {
  WiFiClient client;
  HTTPClient http;
  String url = "http://" + String(FBX_HOST) + path;
  if (!http.begin(client, url)) return false;
  http.addHeader("Content-Type", "application/json");
  if (authHeader) http.addHeader("X-Fbx-App-Auth", authHeader);
  int code = http.POST(body);
  bool ok = (code == 200);
  if (ok) payload = http.getString();
  else Serial.printf("[FBX] POST %s -> HTTP %d\n", path.c_str(), code);
  http.end();
  return ok;
}

// Decouvre dynamiquement la base d'API reelle (ex: /api/v10/) pour
// eviter les erreurs "invalid_token" si la Freebox a ete mise a jour.
void fbxDiscoverApiBase() {
  String payload;
  if (fbxHttpGet("/api_version", payload)) {
    StaticJsonDocument<512> doc;
    if (!deserializeJson(doc, payload)) {
      const char* base = doc["api_base_url"] | "/api/";
      String verStr = String((const char*)(doc["api_version"] | "4.0"));
      int dot = verStr.indexOf('.');
      int major = (dot > 0) ? verStr.substring(0, dot).toInt() : verStr.toInt();
      if (major <= 0) major = 4;
      fbxApiBase = String(base) + "v" + String(major) + "/";
      fbxApiBaseKnown = true;
      Serial.printf("[FBX] API detectee : %s\n", fbxApiBase.c_str());
    }
  }
  if (!fbxApiBaseKnown) {
    fbxApiBase = "/api/v4/";
    Serial.println("[FBX] Detection API echouee -> repli sur /api/v4/");
  }
}

bool fbxGetChallenge(String& challenge) {
  if (!fbxApiBaseKnown) fbxDiscoverApiBase();
  String payload;
  if (!fbxHttpGet(fbxApiBase + "login/", payload)) return false;
  StaticJsonDocument<384> doc;
  if (deserializeJson(doc, payload)) return false;
  if (!(doc["success"] | false)) return false;
  challenge = String((const char*)(doc["result"]["challenge"] | ""));
  return challenge.length() > 0;
}

bool fbxOpenSession() {
  if (strlen(cfg.fbx_app_token) == 0) return false;
  String challenge;
  if (!fbxGetChallenge(challenge)) {
    Serial.println("[FBX] Echec recuperation du challenge");
    return false;
  }
  server.handleClient();
  String password = hmacSha1Hex(cfg.fbx_app_token, challenge.c_str());
  StaticJsonDocument<256> reqDoc;
  reqDoc["app_id"]   = FBX_APP_ID;
  reqDoc["password"] = password;
  String body; serializeJson(reqDoc, body);
  String payload;
  if (!fbxHttpPost(fbxApiBase + "login/session/", body, payload)) return false;
  StaticJsonDocument<512> doc;
  if (deserializeJson(doc, payload)) return false;
  if (!(doc["success"] | false)) {
    Serial.printf("[FBX] Session refusee : %s\n", (const char*)(doc["error_code"] | "?"));
    return false;
  }
  fbxSessionToken = String((const char*)(doc["result"]["session_token"] | ""));
  fbxSessionAt = millis();
  Serial.println("[FBX] Session ouverte");
  return fbxSessionToken.length() > 0;
}

bool fbxMacMatches(const char* macCfg, const String& macFound) {
  if (strlen(macCfg) == 0 || macFound.length() == 0) return false;
  String b = macFound; b.toUpperCase();

  // v3.5 : macCfg peut contenir PLUSIEURS adresses MAC separees par
  // des virgules (ex: "EA:15:8A:69:5A:9A,30:AB:6A:86:F7:B0") - utile
  // car un meme telephone peut presenter une MAC differente selon la
  // bande/le SSID auquel il se connecte (2.4GHz vs 5GHz, reseau
  // principal vs secondaire). On matche si l'une d'elles correspond.
  String liste = String(macCfg);
  int debut = 0;
  while (debut < (int)liste.length()) {
    int virgule = liste.indexOf(',', debut);
    if (virgule < 0) virgule = liste.length();
    String morceau = liste.substring(debut, virgule);
    morceau.trim();
    morceau.toUpperCase();
    if (morceau.length() > 0 && morceau == b) return true;
    debut = virgule + 1;
  }
  return false;
}

// Interroge /lan/browser/pub/ (tous les appareils connus du foyer,
// quel que soit le sous-reseau WiFi) et cherche les 2 MAC configures.
// Requete + parsing dediee pour /lan/browser/pub/ : cette reponse liste
// TOUS les appareils connus du foyer (pas seulement les 2 recherches) et
// peut donc etre volumineuse selon la taille du reseau. On lit directement
// depuis le flux HTTP (sans la bufferiser entierement dans une String
// avant filtrage) pour limiter la RAM utilisee sur l'ESP8266.
bool fbxLanBrowserQuery(bool& p1, bool& p2) {
  WiFiClient client;
  HTTPClient http;
  String url = "http://" + String(FBX_HOST) + fbxApiBase + "lan/browser/pub/";
  if (!http.begin(client, url)) return false;
  http.addHeader("X-Fbx-App-Auth", fbxSessionToken.c_str());
  // v3.5 : force HTTP/1.0 -> evite l'encodage "Transfer-Encoding: chunked"
  // que la bibliotheque HTTPClient ESP8266 ne decode pas toujours
  // correctement en mode flux (getStream()), ce qui polluait le JSON
  // avec un prefixe de taille de bloc (ex: "1f69") avant les donnees.
  http.useHTTP10(true);

  int code = http.GET();
  if (code != 200) {
    Serial.printf("[FBX] GET lan/browser/pub -> HTTP %d\n", code);
    http.end();
    return false;
  }

  Serial.printf("[FBX] RAM libre avant parsing lan/browser : %u octets\n", ESP.getFreeHeap());

  // Filtre JSON : on ne garde que la MAC et l'etat "reachable" de
  // chaque appareil pour limiter la RAM utilisee (le foyer peut
  // compter de nombreux appareils).
  StaticJsonDocument<192> filter;
  filter["success"] = true;
  filter["result"][0]["l2ident"]["id"] = true;
  filter["result"][0]["reachable"]     = true;

  DynamicJsonDocument doc(6144);
  DeserializationError err = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
  http.end();

  if (err) {
    Serial.printf("[FBX] Erreur JSON lan/browser (stream) : %s\n", err.c_str());
    return false;
  }
  if (!(doc["success"] | false)) {
    Serial.printf("[FBX] lan/browser : success=false ou absent apres filtrage JSON (doc.overflowed=%d)\n",
                  doc.overflowed());
    return false;
  }

  for (JsonObject host : doc["result"].as<JsonArray>()) {
    String mac = host["l2ident"]["id"] | "";
    bool reachable = host["reachable"] | false;
    if (reachable && fbxMacMatches(cfg.tel1_mac, mac)) p1 = true;
    if (reachable && fbxMacMatches(cfg.tel2_mac, mac)) p2 = true;
  }
  return true;
}

bool fbxCheckPresence(bool& p1, bool& p2) {
  p1 = false; p2 = false;
  if (strlen(cfg.fbx_app_token) == 0) return false;

  // v3.5 : cette sequence (session + requete lan/browser) peut prendre
  // 1 a 3 secondes de reseau bloquant. On glisse server.handleClient()
  // entre chaque etape pour que l'appli (appui/rafraichissement) ne
  // subisse pas de timeout pendant ce temps (erreurs 1101/1103 sinon).
  if (fbxSessionToken.length() == 0 || millis() - fbxSessionAt > FBX_SESSION_TTL_MS) {
    if (!fbxOpenSession()) return false;
  }
  server.handleClient();

  bool ok = fbxLanBrowserQuery(p1, p2);
  server.handleClient();
  if (!ok) {
    // Session peut-etre expiree cote Freebox -> un seul nouvel essai
    fbxSessionToken = "";
    if (!fbxOpenSession()) return false;
    server.handleClient();
    ok = fbxLanBrowserQuery(p1, p2);
    server.handleClient();
  }
  return ok;
}

// ------------------------------------------------------------
//  APPAIRAGE (a faire une seule fois, depuis la page Paramètres)
// ------------------------------------------------------------
bool fbxAuthorizeStart(int& trackId, String& appToken) {
  if (!fbxApiBaseKnown) fbxDiscoverApiBase();
  StaticJsonDocument<256> reqDoc;
  reqDoc["app_id"]      = FBX_APP_ID;
  reqDoc["app_name"]    = FBX_APP_NAME;
  reqDoc["app_version"] = FBX_APP_VER;
  reqDoc["device_name"] = cfg.nom_porte;
  String body; serializeJson(reqDoc, body);
  String payload;
  if (!fbxHttpPost(fbxApiBase + "login/authorize/", body, payload)) {
    Serial.println("[FBX] authorize/ : requete HTTP echouee (voir code ci-dessus)");
    return false;
  }
  Serial.printf("[FBX] authorize/ reponse brute : %s\n", payload.c_str());
  StaticJsonDocument<384> doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    Serial.printf("[FBX] authorize/ : JSON invalide (%s)\n", err.c_str());
    return false;
  }
  if (!(doc["success"] | false)) {
    const char* reason = doc["msg"] | "";
    if (strlen(reason) == 0) reason = doc["error_code"] | "raison inconnue";
    Serial.printf("[FBX] authorize/ refuse : %s\n", reason);
    return false;
  }
  trackId  = doc["result"]["track_id"] | 0;
  appToken = String((const char*)(doc["result"]["app_token"] | ""));
  return trackId > 0 && appToken.length() > 0;
}

String fbxAuthorizePoll(int trackId) {
  String payload;
  if (!fbxHttpGet(fbxApiBase + "login/authorize/" + String(trackId), payload)) {
    Serial.println("[FBX] poll authorize/ : requete HTTP echouee (voir code ci-dessus)");
    return "error";
  }
  Serial.printf("[FBX] poll authorize/ reponse brute : %s\n", payload.c_str());
  StaticJsonDocument<384> doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    Serial.printf("[FBX] poll authorize/ : JSON invalide (%s)\n", err.c_str());
    return "error";
  }
  if (!(doc["success"] | false)) {
    const char* reason = doc["msg"] | "";
    if (strlen(reason) == 0) reason = doc["error_code"] | "raison inconnue";
    Serial.printf("[FBX] poll authorize/ refuse : %s\n", reason);
    return "error";
  }
  return String((const char*)(doc["result"]["status"] | "error"));
}

// ------------------------------------------------------------
//  ETAT D'APPAIRAGE ASYNCHRONE
//  L'ancienne version bloquait le serveur web jusqu'a 60s en
//  attendant la validation -> impossible si la Freebox est loin
//  et qu'il faut le temps de s'y rendre. Ici, /fbx_pair lance la
//  demande et rend la main immediatement ; loop() sonde le statut
//  en tache de fond (fbxPairTick), et la page consulte l'etat via
//  /fbx_pair_status. Fenetre elargie a 10 minutes.
// ------------------------------------------------------------
#define FBX_PAIR_TIMEOUT_MS  600000UL   // 10 minutes pour aller valider
#define FBX_PAIR_POLL_MS     2500UL     // frequence de sondage du statut

int    fbxPairTrackId    = 0;
String fbxPairAppToken   = "";
String fbxPairStatus     = "idle";   // idle | pending | granted | denied | timeout | error
unsigned long fbxPairStartedAt = 0;
unsigned long fbxPairLastPoll  = 0;

// Demarre une nouvelle demande d'appairage (non bloquant).
bool fbxPairBegin() {
  int trackId;
  String appToken;
  if (!fbxAuthorizeStart(trackId, appToken)) {
    fbxPairStatus = "error";
    return false;
  }
  fbxPairTrackId  = trackId;
  fbxPairAppToken = appToken;
  fbxPairStatus   = "pending";
  fbxPairStartedAt = millis();
  fbxPairLastPoll  = millis();
  Serial.println("[FBX] Demande d'appairage envoyee. Valider sur l'ecran/l'appli Freebox (10 min max)...");
  return true;
}

// Appelee depuis loop() : sonde le statut sans bloquer le serveur.
void fbxPairTick() {
  if (fbxPairStatus != "pending") return;

  if (millis() - fbxPairStartedAt > FBX_PAIR_TIMEOUT_MS) {
    fbxPairStatus = "timeout";
    Serial.println("[FBX] Appairage : delai depasse (10 min)");
    return;
  }
  if (millis() - fbxPairLastPoll < FBX_PAIR_POLL_MS) return;
  fbxPairLastPoll = millis();

  String status = fbxAuthorizePoll(fbxPairTrackId);
  Serial.printf("[FBX] Statut appairage : %s\n", status.c_str());

  if (status == "granted") {
    Serial.printf("[FBX-DIAG] Token recu de la Freebox : %u car.\n", (unsigned)fbxPairAppToken.length());
    strlcpy(cfg.fbx_app_token, fbxPairAppToken.c_str(), sizeof(cfg.fbx_app_token));
    Serial.printf("[FBX-DIAG] Token copie dans cfg : %u car.\n", (unsigned)strlen(cfg.fbx_app_token));
    cfg.fbx_active = true;
    demandeSauvegarde = true;
    demandeInstant     = millis();
    fbxPairStatus = "granted";
  } else if (status == "denied" || status == "error") {
    fbxPairStatus = status;
  }
  // si "pending", on continue a sonder au prochain tour de loop()
}

// ============================================================
//  ALERTES SMS Free Mobile
// ============================================================
bool envoyerSMSFree(const char* user, const char* token, String msg) {
  if (strlen(user) == 0 || strlen(token) == 0) return false;
  if (WiFi.status() != WL_CONNECTED) return false;

  msg.replace(" ", "%20");
  msg.replace("\n", "%0A");

  String url = "https://smsapi.free-mobile.fr/sendmsg";
  url += "?user=" + String(user);
  url += "&pass=" + String(token);
  url += "&msg=" + msg;

  std::unique_ptr<BearSSL::WiFiClientSecure> client(new BearSSL::WiFiClientSecure);
  client->setInsecure();

  HTTPClient http;
  http.begin(*client, url);
  int code = http.GET();
  http.end();
  Serial.printf("[SMS] -> %s : HTTP %d\n", user, code);
  return (code == 200);
}

// --- Notification ntfy.sh (v3.6) : fonctionne avec tout operateur ---
bool envoyerNtfy(const String& msg) {
  if (WiFi.status() != WL_CONNECTED) return false;
  std::unique_ptr<BearSSL::WiFiClientSecure> client(new BearSSL::WiFiClientSecure);
  client->setInsecure();
  HTTPClient http;
  http.begin(*client, String("https://ntfy.sh/") + cfg.ntfy_topic);
  http.addHeader("Title", "Garage");
  http.addHeader("Priority", "high");
  int code = http.POST(msg);
  http.end();
  Serial.printf("[NTFY] -> %s : HTTP %d\n", cfg.ntfy_topic, code);
  return (code == 200);
}

// Point d'entree unique des alertes. Si un sujet ntfy est configure,
// on notifie via ntfy (une seule fois : seul l'appel "destinataire 1"
// envoie, l'appel "destinataire 2" est ignore). Sinon SMS Free Mobile.
bool envoyerSMS(const char* user, const char* token, String msg) {
  if (strlen(cfg.ntfy_topic) > 0) {
    if (user != cfg.sms1_user) return true;   // 2e destinataire : deja notifie
    return envoyerNtfy(msg);
  }
  return envoyerSMSFree(user, token, msg);
}

// ============================================================
//  MISE A JOUR AUTOMATIQUE DU FIRMWARE (v3.7)
//  La configuration (LittleFS) n'est pas touchee par la mise a jour.
// ============================================================
void majVerifier() {
  if (WiFi.status() != WL_CONNECTED) { majStatut = "WiFi indisponible"; return; }
  if (doorState == DOOR_OPENING || doorState == DOOR_CLOSING || relayActive) {
    majStatut = "Porte en mouvement, reessayez dans un moment";
    return;
  }
  String base = MAJ_URL;
  if (base.indexOf("UTILISATEUR") >= 0) { majStatut = "Adresse de mise a jour non configuree"; return; }

  std::unique_ptr<BearSSL::WiFiClientSecure> client(new BearSSL::WiFiClientSecure);
  client->setInsecure();

  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(10000);
  if (!http.begin(*client, base + "version.txt")) { majStatut = "Adresse invalide"; return; }
  int code = http.GET();
  if (code != 200) {
    majStatut = "Echec lecture de la version (HTTP " + String(code) + ")";
    Serial.println("[MAJ] " + majStatut);
    http.end();
    return;
  }
  int distante = http.getString().toInt();
  http.end();

  if (distante <= FW_VERSION) {
    majStatut = String("A jour (version ") + FW_VERSION_STR + ")";
    Serial.println("[MAJ] " + majStatut);
    return;
  }

  majStatut = "Installation de la version " + String(distante) + "...";
  Serial.println("[MAJ] " + majStatut);
  ESPhttpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  ESPhttpUpdate.rebootOnUpdate(true);          // redemarre tout seul apres succes
  t_httpUpdate_return ret = ESPhttpUpdate.update(*client, base + "firmware.bin");
  // On ne revient ici qu'en cas d'echec (succes = redemarrage immediat).
  if (ret == HTTP_UPDATE_NO_UPDATES) majStatut = "Aucune mise a jour";
  else majStatut = "Echec installation : " + ESPhttpUpdate.getLastErrorString();
  Serial.println("[MAJ] " + majStatut);
}

void checkAlerte() {
  if (doorState == DOOR_CLOSED) return;
  if (alerteSent)               return;
  if (porteOuvreDepuis == 0)    return;

  // v3.5 : evite de re-verifier/re-logger a CHAQUE tour de boucle
  // (des centaines de fois par seconde) tant que la porte reste
  // ouverte avec quelqu'un present - une fois par minute suffit.
  static unsigned long derniereVerif = 0;
  if (millis() - derniereVerif < 60000UL) return;
  derniereVerif = millis();

  unsigned long delaiMS = (unsigned long)cfg.delai_alerte * 60000UL;
  if (millis() - porteOuvreDepuis < delaiMS) return;

  if (quelquUnPresent) {
    Serial.println("[ALERTE] Quelqu'un present -> pas d'alerte");
    return;
  }

  unsigned long mins = (millis() - porteOuvreDepuis) / 60000;
  String etat = (doorState == DOOR_OPEN) ? "ouverte" : "non fermee";
  String msg = "ALERTE : " + String(cfg.nom_porte) +
               " " + etat + " depuis " + String(mins) +
               " min. Personne detectee a la maison.";

  Serial.println("[ALERTE] " + msg);
  bool ok1 = envoyerSMS(cfg.sms1_user, cfg.sms1_token, msg);
  bool ok2 = true;
  if (strlen(cfg.sms2_user) > 0)
    ok2 = envoyerSMS(cfg.sms2_user, cfg.sms2_token, msg);

  if (ok1 || ok2) {
    alerteSent = true;
    alerteEnvoyeeAt = millis();
    Serial.println("[ALERTE] SMS envoye(s) OK");
  }
}

// ============================================================
//  FERMETURE AUTOMATIQUE DE SECURITE (v3.5)
//  Optionnelle, desactivee par defaut. Si la porte reste ouverte
//  un certain delai APRES l'envoi du SMS d'alerte (donc personne
//  detectee a la maison), ET que l'heure actuelle est dans la
//  plage nocturne configuree, force une impulsion de fermeture.
//  Envoie un second SMS pour informer que la fermeture a ete
//  forcee, par transparence.
//  ATTENTION SECURITE : ce systeme n'a pas de detection d'obstacle
//  (contrairement a une motorisation pro avec cellule photo-
//  electrique) - a n'activer qu'en connaissance de cause, et de
//  preference sur une plage horaire ou aucun passage n'est attendu.
// ============================================================
void checkFermetureAutoSecurite() {
  if (!cfg.fermeture_auto_active) return;   // fonction desactivee (defaut)
  if (doorState == DOOR_CLOSED)   return;
  if (fermetureAutoDeclenchee)    return;   // deja declenchee pour ce cycle
  if (!ntpSync)                   return;   // heure pas encore connue -> pas de risque
  if (porteOuvreDepuis == 0)      return;

  // v3.5 : mode "systematique" (fermeture_auto_ignorer_presence) -> pour
  // les installations ou le garage n'est pas visible depuis les pieces de
  // vie : on ferme la nuit meme si quelqu'un est detecte present a la
  // maison, et sans attendre le 1er SMS d'alerte (qui ne part jamais si
  // quelqu'un est present). Comportement historique inchange par defaut.
  bool modeSysteme = cfg.fermeture_auto_ignorer_presence;

  if (!modeSysteme) {
    if (!alerteSent)     return;   // seulement apres le 1er SMS d'alerte
    if (quelquUnPresent) return;   // jamais si quelqu'un est detecte present
  }

  time_t now = time(nullptr);
  struct tm* t = localtime(&now);
  if (t->tm_year < 120) return;

  // Plage nocturne (gere le passage a minuit, ex: 22h -> 6h)
  int h = t->tm_hour;
  bool dansPlage;
  if (cfg.fermeture_auto_heure_debut <= cfg.fermeture_auto_heure_fin)
    dansPlage = (h >= cfg.fermeture_auto_heure_debut && h < cfg.fermeture_auto_heure_fin);
  else
    dansPlage = (h >= cfg.fermeture_auto_heure_debut || h < cfg.fermeture_auto_heure_fin);
  if (!dansPlage) return;

  // Delai avant fermeture : depuis le SMS d'alerte (mode normal, absence),
  // ou depuis l'ouverture de la porte (mode systematique, pas de SMS
  // garanti puisqu'on peut fermer alors que quelqu'un est present).
  unsigned long delaiMs = (unsigned long)cfg.fermeture_auto_delai_min * 60000UL;
  unsigned long depuisMs = modeSysteme ? (millis() - porteOuvreDepuis)
                                        : (millis() - alerteEnvoyeeAt);
  if (depuisMs < delaiMs) return;

  Serial.println(modeSysteme
    ? "[SECURITE] Fermeture automatique declenchee (porte restee ouverte, plage nocturne, mode systematique)"
    : "[SECURITE] Fermeture automatique declenchee (porte restee ouverte, personne absente, plage nocturne)");
  triggerRelay();
  fermetureAutoDeclenchee = true;

  String msg = "SECURITE : " + String(cfg.nom_porte) +
               " a ete fermee AUTOMATIQUEMENT car restee ouverte trop longtemps" +
               (modeSysteme ? "." : ", personne absente.");
  envoyerSMS(cfg.sms1_user, cfg.sms1_token, msg);
  if (strlen(cfg.sms2_user) > 0)
    envoyerSMS(cfg.sms2_user, cfg.sms2_token, msg);
}

// ============================================================
//  ALERTE QUOTIDIENNE A HEURE FIXE (v3.4)
//  Chaque jour a l'heure parametree, si la porte est OUVERTE
//  (non fermee), envoie le message personnalise. Une seule fois
//  par jour grace au garde-fou alerteHeureDernierJour.
// ============================================================
void checkAlerteHeureFixe() {
  if (!cfg.alerte_h_active) return;       // fonction desactivee
  if (!ntpSync)             return;       // heure pas encore connue

  time_t now = time(nullptr);
  struct tm* t = localtime(&now);
  if (t->tm_year < 120) return;           // annee < 2020 => heure invalide

  // L'heure courante correspond-elle a l'heure programmee ?
  if (t->tm_hour != cfg.alerte_h_heure)  return;
  if (t->tm_min  != cfg.alerte_h_minute) return;

  // Deja envoye aujourd'hui ? (tm_yday = jour de l'annee 0-365)
  if (alerteHeureDernierJour == t->tm_yday) return;

  // Condition : la porte doit etre OUVERTE (= non fermee)
  if (doorState == DOOR_CLOSED) {
    // Porte fermee a l'heure dite : rien a signaler, mais on
    // marque le jour pour ne pas re-tester toute la minute.
    alerteHeureDernierJour = t->tm_yday;
    Serial.println("[ALERTE-H] Heure du controle : porte fermee, OK");
    return;
  }

  // Porte ouverte a l'heure dite -> on envoie le message perso
  String msg = String(cfg.alerte_h_msg);
  Serial.printf("[ALERTE-H] %02d:%02d porte ouverte -> SMS : %s\n",
                t->tm_hour, t->tm_min, msg.c_str());

  bool ok1 = envoyerSMS(cfg.sms1_user, cfg.sms1_token, msg);
  bool ok2 = true;
  if (strlen(cfg.sms2_user) > 0)
    ok2 = envoyerSMS(cfg.sms2_user, cfg.sms2_token, msg);

  // On marque le jour meme si l'envoi a echoue, pour ne pas
  // spammer toute la minute. Nouvelle tentative demain.
  alerteHeureDernierJour = t->tm_yday;

  if (ok1 || ok2) Serial.println("[ALERTE-H] SMS envoye(s) OK");
  else            Serial.println("[ALERTE-H] Echec envoi SMS");
}

// ============================================================
//  HTML PRINCIPAL (PWA)
// ============================================================
const char HTML_MAIN[] PROGMEM = R"==(
<!DOCTYPE html>
<html lang="fr">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1,user-scalable=no">
<meta name="mobile-web-app-capable" content="yes">
<meta name="apple-mobile-web-app-capable" content="yes">
<meta name="theme-color" content="#0f172a">
<title>Porte Garage</title>
<link rel="manifest" href="/manifest.json">
<style>
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
body{margin:0;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;
     background:#0f172a;color:#f1f5f9;min-height:100vh;
     display:flex;flex-direction:column;align-items:center;padding:0 0 40px}
header{width:100%;background:linear-gradient(135deg,#1e293b,#0f172a);
       padding:16px;text-align:center;border-bottom:1px solid #334155}
h1{margin:0;font-size:1.2em;font-weight:700;color:#94a3b8}
h1 span{color:#38bdf8}
.card{background:#1e293b;border:1px solid #334155;border-radius:20px;
      padding:22px;margin:16px;width:calc(100% - 32px);max-width:420px}
.state-icon{font-size:4.5em;text-align:center;margin:8px 0}
.state-label{text-align:center;font-size:1.5em;font-weight:700;
             letter-spacing:2px;margin:4px 0 14px}
.open   .state-label{color:#4ade80}
.closed .state-label{color:#f87171}
.opening .state-label,.closing .state-label{color:#fbbf24}
.unknown .state-label{color:#94a3b8}
.sensors{display:flex;gap:8px;justify-content:center;margin-bottom:12px}
.badge{padding:5px 12px;border-radius:20px;font-size:.8em;font-weight:600;border:1px solid}
.badge.on {background:#052e16;color:#4ade80;border-color:#166534}
.badge.off{background:#1c1917;color:#78716c;border-color:#44403c}
.presence{text-align:center;font-size:.85em;margin-bottom:12px;padding:8px;
          background:#0f172a;border-radius:10px}
.present{color:#4ade80}.absent{color:#f87171}.unknown-p{color:#94a3b8}
.btn{display:block;width:100%;padding:16px;border:none;border-radius:14px;
     font-size:1.05em;font-weight:700;cursor:pointer;margin-top:10px;
     letter-spacing:.5px;transition:all .15s}
.btn-trigger{background:linear-gradient(135deg,#3b82f6,#1d4ed8);color:#fff}
.btn-trigger:active{transform:scale(.97)}
.btn-settings{background:#334155;color:#94a3b8}
.info-grid{display:grid;grid-template-columns:1fr 1fr;gap:8px;margin-top:12px}
.info-item{background:#0f172a;border-radius:10px;padding:8px;text-align:center}
.info-val{font-size:1em;font-weight:700;color:#38bdf8}
.info-lab{font-size:.7em;color:#64748b;margin-top:2px}
.alerte{background:#450a0a;border:1px solid #7f1d1d;border-radius:10px;
        padding:10px;text-align:center;color:#f87171;font-size:.85em;margin-top:10px}
.toast{position:fixed;bottom:30px;left:50%;transform:translateX(-50%);
       background:#334155;color:#f1f5f9;padding:12px 24px;border-radius:30px;
       font-size:.9em;opacity:0;transition:opacity .3s;z-index:999;white-space:nowrap}
.toast.show{opacity:1}
footer{color:#334155;font-size:.75em;padding-top:20px;text-align:center}
</style>
</head>
<body>
<header><h1>🚗 <span id="nomPorte">Garage</span></h1></header>
<div class="card" id="doorCard">
  <div class="state-icon" id="stateIcon">❓</div>
  <div class="state-label" id="stateLabel">Chargement...</div>
  <div class="sensors">
    <span class="badge" id="badgeOpen">⭕ Ouvert</span>
    <span class="badge" id="badgeClsd">⭕ Fermé</span>
  </div>
  <div class="presence" id="presence">
    <span class="unknown-p">📱 Détection présence...</span>
  </div>
  <div class="alerte" id="alerteZone" style="display:none"></div>
  <button class="btn btn-trigger" onclick="trigger()">⚡ Déclencher</button>
  <div class="info-grid">
    <div class="info-item"><div class="info-val" id="valRssi">—</div><div class="info-lab">WiFi dBm</div></div>
    <div class="info-item"><div class="info-val" id="valUptime">—</div><div class="info-lab">Uptime</div></div>
    <div class="info-item"><div class="info-val" id="valIP">—</div><div class="info-lab">IP</div></div>
    <div class="info-item"><div class="info-val" id="valAlerte">—</div><div class="info-lab">Alerte dans</div></div>
  </div>
  <button class="btn btn-settings" onclick="location='/settings'">⚙️ Paramètres</button>
</div>
<div class="toast" id="toast"></div>
<footer>ESP8266 D1 Mini Pro — Garage Controller v3.7</footer>
<script>
const icons={open:'🟢',closed:'🔴',opening:'🟡',closing:'🟡',unknown:'❓'};
const labels={open:'OUVERTE',closed:'FERMÉE',opening:'EN OUVERTURE',closing:'EN FERMETURE',unknown:'INCONNU'};
function showToast(msg,ms=2200){const t=document.getElementById('toast');t.textContent=msg;t.classList.add('show');setTimeout(()=>t.classList.remove('show'),ms);}
function fmtUptime(s){if(!s)return'—';const h=Math.floor(s/3600),m=Math.floor((s%3600)/60);return h?h+'h'+String(m).padStart(2,'0')+'m':m+'m'+(s%60)+'s';}
function fmtAlerte(ms){if(ms<=0)return'⚠️ Bientôt';const m=Math.floor(ms/60000),s=Math.floor((ms%60000)/1000);return m>0?m+'min':s+'sec';}
function updateUI(d){
  document.getElementById('nomPorte').textContent=d.nom_porte||'Garage';
  const card=document.getElementById('doorCard');
  card.className='card '+(d.state||'unknown');
  document.getElementById('stateIcon').textContent=icons[d.state]||'❓';
  document.getElementById('stateLabel').textContent=labels[d.state]||'INCONNU';
  const bo=document.getElementById('badgeOpen');
  const bc=document.getElementById('badgeClsd');
  bo.className='badge '+(d.sensor_open?'on':'off');
  bc.className='badge '+(d.sensor_closed?'on':'off');
  bo.textContent=(d.sensor_open?'🟢':'⭕')+' Ouvert';
  bc.textContent=(d.sensor_closed?'🔴':'⭕')+' Fermé';
  const pEl=document.getElementById('presence');
  if(d.tel1_ip||d.tel2_ip||d.tel1_mac||d.tel2_mac){
    pEl.innerHTML=d.quelquun_present?'<span class="present">🏠 Quelqu\'un à la maison</span>':'<span class="absent">🚗 Tout le monde absent</span>';
  }else{pEl.innerHTML='<span class="unknown-p">📱 Aucun tél configuré</span>';}
  const az=document.getElementById('alerteZone');
  if(d.state!=='closed'&&!d.quelquun_present&&d.alerte_dans_ms>0){az.style.display='block';az.textContent='⏱️ Alerte SMS dans '+fmtAlerte(d.alerte_dans_ms);}
  else if(d.state!=='closed'&&!d.quelquun_present&&d.alerte_dans_ms<=0&&d.alerte_sent){az.style.display='block';az.textContent='📨 Alerte SMS envoyée !';}
  else{az.style.display='none';}
  document.getElementById('valRssi').textContent=(d.rssi||'—')+'dBm';
  document.getElementById('valUptime').textContent=fmtUptime(d.uptime);
  document.getElementById('valIP').textContent=d.ip||'—';
  document.getElementById('valAlerte').textContent=d.state!=='closed'&&!d.quelquun_present?fmtAlerte(d.alerte_dans_ms):'—';
}
async function fetchState(){try{const r=await fetch('/api/state',{signal:AbortSignal.timeout(8000)});if(!r.ok)throw new Error();updateUI(await r.json());}catch{showToast('⚠️ Connexion perdue...');}}
async function trigger(){try{const r=await fetch('/api/trigger',{method:'POST',signal:AbortSignal.timeout(8000)});const d=await r.json();showToast(d.ok?'✅ Commande envoyée !':'❌ Erreur');setTimeout(fetchState,700);}catch{showToast('❌ Erreur réseau');}}
fetchState();
setInterval(fetchState,3000);
if('serviceWorker'in navigator){navigator.serviceWorker.register('/sw.js').catch(()=>{});}
</script>
</body>
</html>
)==";

// ============================================================
//  HTML PARAMÈTRES
// ============================================================
const char HTML_SETTINGS[] PROGMEM = R"==(
<!DOCTYPE html>
<html lang="fr">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<meta name="theme-color" content="#0f172a">
<title>Paramètres</title>
<style>
*{box-sizing:border-box}
body{margin:0;font-family:-apple-system,sans-serif;background:#0f172a;color:#f1f5f9;padding-bottom:40px}
header{background:#1e293b;padding:14px 18px;border-bottom:1px solid #334155;display:flex;align-items:center;gap:10px}
header a{color:#38bdf8;text-decoration:none;font-size:1.4em}
h1{margin:0;font-size:1em;color:#94a3b8}
.container{padding:14px;max-width:500px;margin:0 auto}
.section{background:#1e293b;border:1px solid #334155;border-radius:14px;padding:18px;margin-bottom:12px}
.section h2{margin:0 0 12px;font-size:.78em;text-transform:uppercase;letter-spacing:2px;color:#64748b}
label{display:block;font-size:.83em;color:#94a3b8;margin:10px 0 3px}
label:first-of-type{margin-top:0}
input[type=text],input[type=password],input[type=number]{width:100%;padding:11px;background:#0f172a;border:1px solid #334155;border-radius:10px;color:#f1f5f9;font-size:.95em;outline:none}
input:focus{border-color:#38bdf8}
.pw-wrap{position:relative}
.pw-wrap input{padding-right:44px}
.pw-toggle{position:absolute;right:8px;top:50%;transform:translateY(-50%);background:none;border:none;font-size:1.1em;cursor:pointer;color:#64748b;padding:4px}
.info{background:#0f172a;border-left:3px solid #38bdf8;padding:8px;border-radius:5px;font-size:.78em;color:#94a3b8;margin-top:10px;line-height:1.6}
.btn-save{display:block;width:100%;padding:14px;background:linear-gradient(135deg,#0ea5e9,#0369a1);border:none;border-radius:12px;color:#fff;font-size:1em;font-weight:700;cursor:pointer;margin-top:8px}
.btn-danger{background:linear-gradient(135deg,#ef4444,#b91c1c)}
.msg{padding:10px;border-radius:10px;text-align:center;margin-top:10px;font-size:.9em;display:none}
.msg.ok{background:#052e16;color:#4ade80}
.msg.err{background:#450a0a;color:#f87171}
</style>
</head>
<body>
<header><a href="/">←</a><h1>⚙️ Paramètres</h1></header>
<div class="container">
  <div class="section">
    <h2>🚗 Porte</h2>
    <label>Nom de cette porte</label>
    <input type="text" id="nom_porte" placeholder="Garage Voiture">
  </div>
  <div class="section">
    <h2>📶 WiFi</h2>
    <label>SSID (nom du réseau)</label>
    <input type="text" id="wifi_ssid" placeholder="MonWiFi" autocomplete="off">
    <label>Mot de passe WiFi</label>
    <div class="pw-wrap">
      <input type="password" id="wifi_pass" placeholder="Laisser vide pour ne pas modifier">
      <button type="button" class="pw-toggle" onclick="togglePw('wifi_pass',this)">👁</button>
    </div>
  </div>
  <div class="section">
    <h2>📱 Détection présence (ping local)</h2>
    <div class="info">IP fixe des téléphones. Si un répond → quelqu'un est là → pas d'alerte SMS. Ne fonctionne que si le téléphone est sur le même sous-réseau que l'ESP.</div>
    <label>IP téléphone 1</label>
    <input type="text" id="tel1_ip" placeholder="192.168.1.50">
    <label>IP téléphone 2 (optionnel)</label>
    <input type="text" id="tel2_ip" placeholder="192.168.1.51">
    <label>Délai avant alerte (minutes)</label>
    <input type="number" id="delai_alerte" min="1" max="60" placeholder="5">
  </div>
  <div class="section">
    <h2>🌐 Détection présence (Freebox, multi-réseaux)</h2>
    <div class="info">Interroge directement la Freebox : détecte le téléphone même s'il change de point d'accès WiFi à la maison. Prioritaire sur le ping ci-dessus ; repli automatique sur le ping si la Freebox ne répond pas.</div>
    <label>
      <input type="checkbox" id="fbx_active" style="width:auto;margin-right:8px">
      Activer la détection via Freebox
    </label>
    <label>Adresse(s) MAC téléphone 1 (séparées par virgule si plusieurs réseaux/bandes)</label>
    <input type="text" id="tel1_mac" placeholder="AA:BB:CC:DD:EE:FF,AA:BB:CC:DD:EE:FF" autocapitalize="none">
    <label>Adresse(s) MAC téléphone 2 (optionnel)</label>
    <input type="text" id="tel2_mac" placeholder="AA:BB:CC:DD:EE:FF,AA:BB:CC:DD:EE:FF" autocapitalize="none">
    <button type="button" class="btn-save" onclick="fbxPair()" style="margin-top:14px;background:linear-gradient(135deg,#8b5cf6,#6d28d9)">🔗 Appairer avec la Freebox</button>
    <div class="info" id="fbxPairStatus" style="display:none;margin-top:10px"></div>
    <div class="info" id="fbxPairedInfo" style="display:none;margin-top:10px">✅ Appairage déjà effectué</div>
  </div>
  <div class="section">
    <h2>⏰ Alerte quotidienne à heure fixe</h2>
    <div class="info">Chaque jour à l'heure choisie, si la porte est ouverte, un SMS personnalisé est envoyé.</div>
    <label>
      <input type="checkbox" id="alerte_h_active" style="width:auto;margin-right:8px">
      Activer l'alerte à heure fixe
    </label>
    <div style="display:flex;gap:10px;margin-top:10px">
      <div style="flex:1">
        <label>Heure (0-23)</label>
        <input type="number" id="alerte_h_heure" min="0" max="23" placeholder="22">
      </div>
      <div style="flex:1">
        <label>Minute (0-59)</label>
        <input type="number" id="alerte_h_minute" min="0" max="59" placeholder="0">
      </div>
    </div>
    <label>Message personnalisé</label>
    <input type="text" id="alerte_h_msg" maxlength="95" placeholder="Rappel : porte de garage ouverte ce soir.">
  </div>
  <div class="section">
    <h2>🚨 Fermeture automatique de sécurité</h2>
    <div class="info" style="color:#f87171;border-left:3px solid #f87171;padding-left:10px">
      ⚠️ Attention : ce système n'a AUCUNE détection d'obstacle (pas de
      cellule photoélectrique). Une fermeture forcée peut endommager
      un véhicule ou blesser une personne/un animal se trouvant sur le
      passage. À activer uniquement sur une plage horaire où aucun
      passage n'est attendu.
    </div>
    <label>
      <input type="checkbox" id="fermeture_auto_active" style="width:auto;margin-right:8px">
      Activer la fermeture automatique
    </label>
    <div class="info">Si la porte reste ouverte après l'envoi du SMS d'alerte (personne absente), elle sera fermée de force au bout du délai ci-dessous, uniquement durant la plage horaire nocturne configurée.</div>
    <label>Délai après le SMS d'alerte (minutes)</label>
    <input type="number" id="fermeture_auto_delai_min" min="1" max="180" placeholder="20">
    <div style="display:flex;gap:10px;margin-top:10px">
      <div style="flex:1">
        <label>Plage nocturne — début (0-23h)</label>
        <input type="number" id="fermeture_auto_heure_debut" min="0" max="23" placeholder="22">
      </div>
      <div style="flex:1">
        <label>Plage nocturne — fin (0-23h)</label>
        <input type="number" id="fermeture_auto_heure_fin" min="0" max="23" placeholder="6">
      </div>
    </div>
    <label style="margin-top:12px;display:block">
      <input type="checkbox" id="fermeture_auto_ignorer_presence" style="width:auto;margin-right:8px">
      Fermeture systématique (présent ou absent)
    </label>
    <div class="info" style="color:#f87171;border-left:3px solid #f87171;padding-left:10px">
      ⚠️ Si coché, la porte sera fermée de force durant la plage nocturne
      même si quelqu'un est détecté présent à la maison — à n'utiliser que
      si le garage n'est pas visible/audible depuis les pièces de vie.
      Le délai ci-dessus est alors compté depuis l'ouverture de la porte
      (et non depuis un SMS d'alerte, qui ne part pas si quelqu'un est présent).
    </div>
  </div>
  <div class="section">
    <h2>🔔 Notifications ntfy.sh (sans SMS)</h2>
    <div class="info">Pour les abonnés non-Free Mobile. Si un sujet est renseigné, les alertes passent par ntfy (app ntfy sur chaque téléphone, abonnement à ce sujet) et les SMS ci-dessous sont ignorés. Choisir un nom long et aléatoire, ex : garage-dupont-x7k29q. Laisser vide pour garder les SMS.</div>
    <label>Sujet ntfy</label>
    <input type="text" id="ntfy_topic" maxlength="60" placeholder="garage-nom-x7k29q">
  </div>
  <div class="section">
    <h2>📨 SMS Free Mobile — Destinataire 1</h2>
    <label>Numéro Free Mobile</label>
    <input type="text" id="sms1_user" placeholder="0612345678">
    <label>Token API</label>
    <div class="pw-wrap">
      <input type="password" id="sms1_token" placeholder="Laisser vide pour ne pas modifier">
      <button type="button" class="pw-toggle" onclick="togglePw('sms1_token',this)">👁</button>
    </div>
  </div>
  <div class="section">
    <h2>📨 SMS Free Mobile — Destinataire 2 (optionnel)</h2>
    <label>Numéro Free Mobile</label>
    <input type="text" id="sms2_user" placeholder="0612345678">
    <label>Token API</label>
    <div class="pw-wrap">
      <input type="password" id="sms2_token" placeholder="Laisser vide pour ne pas modifier">
      <button type="button" class="pw-toggle" onclick="togglePw('sms2_token',this)">👁</button>
    </div>
  </div>
  <div class="section">
    <h2>🔐 Accès interface web</h2>
    <label>Nom d'utilisateur</label>
    <input type="text" id="web_user" placeholder="admin">
    <label>Mot de passe interface</label>
    <div class="pw-wrap">
      <input type="password" id="web_pass" placeholder="Laisser vide pour ne pas modifier">
      <button type="button" class="pw-toggle" onclick="togglePw('web_pass',this)">👁</button>
    </div>
  </div>
  <div class="section">
    <h2>🔄 Mise à jour OTA</h2>
    <label>Mot de passe OTA</label>
    <div class="pw-wrap">
      <input type="password" id="ota_pass" placeholder="Laisser vide pour ne pas modifier">
      <button type="button" class="pw-toggle" onclick="togglePw('ota_pass',this)">👁</button>
    </div>
  </div>
  <div class="section">
    <h2>⬆️ Mise à jour du firmware</h2>
    <div class="info">Version installée : <strong id="fw_version">…</strong>. Le boîtier peut vérifier chaque nuit (vers 3 h, porte fermée) si une nouvelle version est disponible, l'installer puis redémarrer. Vos réglages sont conservés. Ne coupez pas l'alimentation pendant une mise à jour.</div>
    <label>
      <input type="checkbox" id="maj_auto" style="width:auto;margin-right:8px">
      Mise à jour automatique la nuit
    </label>
    <button class="btn-save" type="button" onclick="majMaintenant()" style="margin-top:12px">⬆️ Vérifier / mettre à jour maintenant</button>
    <div class="info" id="maj_statut" style="margin-top:10px"></div>
  </div>
  <button class="btn-save" onclick="saveSettings()">💾 Enregistrer &amp; Redémarrer</button>
  <button class="btn-save btn-danger" onclick="resetSettings()" style="margin-top:8px">🗑️ Réinitialiser</button>
  <div class="msg" id="msg"></div>
</div>
<script>
function togglePw(id,btn){const i=document.getElementById(id);if(i.type==='password'){i.type='text';btn.textContent='🙈';}else{i.type='password';btn.textContent='👁';}}
async function loadSettings(){
  try{
    const r=await fetch('/api/config');const d=await r.json();
    document.getElementById('nom_porte').value=d.nom_porte||'';
    document.getElementById('wifi_ssid').value=d.wifi_ssid||'';
    document.getElementById('tel1_ip').value=d.tel1_ip||'';
    document.getElementById('tel2_ip').value=d.tel2_ip||'';
    document.getElementById('fbx_active').checked=!!d.fbx_active;
    document.getElementById('tel1_mac').value=d.tel1_mac||'';
    document.getElementById('tel2_mac').value=d.tel2_mac||'';
    document.getElementById('fbxPairedInfo').style.display=d.fbx_paired?'block':'none';
    document.getElementById('delai_alerte').value=d.delai_alerte||5;
    document.getElementById('sms1_user').value=d.sms1_user||'';
    document.getElementById('ntfy_topic').value=d.ntfy_topic||'';
    document.getElementById('maj_auto').checked=!!d.maj_auto;
    document.getElementById('fw_version').textContent=d.fw_version||'?';
    document.getElementById('maj_statut').textContent=d.maj_statut||'';
    document.getElementById('sms2_user').value=d.sms2_user||'';
    document.getElementById('web_user').value=d.web_user||'admin';
    document.getElementById('alerte_h_active').checked=!!d.alerte_h_active;
    document.getElementById('alerte_h_heure').value=(d.alerte_h_heure!=null)?d.alerte_h_heure:22;
    document.getElementById('alerte_h_minute').value=(d.alerte_h_minute!=null)?d.alerte_h_minute:0;
    document.getElementById('alerte_h_msg').value=d.alerte_h_msg||'';
    document.getElementById('fermeture_auto_active').checked=!!d.fermeture_auto_active;
    document.getElementById('fermeture_auto_delai_min').value=(d.fermeture_auto_delai_min!=null)?d.fermeture_auto_delai_min:20;
    document.getElementById('fermeture_auto_heure_debut').value=(d.fermeture_auto_heure_debut!=null)?d.fermeture_auto_heure_debut:22;
    document.getElementById('fermeture_auto_heure_fin').value=(d.fermeture_auto_heure_fin!=null)?d.fermeture_auto_heure_fin:6;
    document.getElementById('fermeture_auto_ignorer_presence').checked=!!d.fermeture_auto_ignorer_presence;
  }catch(e){showMsg('❌ Erreur chargement',false);}
}
function showMsg(t,ok){const m=document.getElementById('msg');m.textContent=t;m.className='msg '+(ok?'ok':'err');m.style.display='block';}
async function saveSettings(){
  const body={
    nom_porte:document.getElementById('nom_porte').value,
    wifi_ssid:document.getElementById('wifi_ssid').value,
    wifi_pass:document.getElementById('wifi_pass').value,
    tel1_ip:document.getElementById('tel1_ip').value,
    tel2_ip:document.getElementById('tel2_ip').value,
    fbx_active:document.getElementById('fbx_active').checked,
    tel1_mac:document.getElementById('tel1_mac').value,
    tel2_mac:document.getElementById('tel2_mac').value,
    delai_alerte:parseInt(document.getElementById('delai_alerte').value)||5,
    sms1_user:document.getElementById('sms1_user').value,
    ntfy_topic:document.getElementById('ntfy_topic').value.trim(),
    maj_auto:document.getElementById('maj_auto').checked,
    sms1_token:document.getElementById('sms1_token').value,
    sms2_user:document.getElementById('sms2_user').value,
    sms2_token:document.getElementById('sms2_token').value,
    web_user:document.getElementById('web_user').value,
    web_pass:document.getElementById('web_pass').value,
    ota_pass:document.getElementById('ota_pass').value,
    alerte_h_active:document.getElementById('alerte_h_active').checked,
    alerte_h_heure:parseInt(document.getElementById('alerte_h_heure').value)||0,
    alerte_h_minute:parseInt(document.getElementById('alerte_h_minute').value)||0,
    alerte_h_msg:document.getElementById('alerte_h_msg').value,
    fermeture_auto_active:document.getElementById('fermeture_auto_active').checked,
    fermeture_auto_delai_min:parseInt(document.getElementById('fermeture_auto_delai_min').value)||20,
    fermeture_auto_heure_debut:parseInt(document.getElementById('fermeture_auto_heure_debut').value)||22,
    fermeture_auto_heure_fin:parseInt(document.getElementById('fermeture_auto_heure_fin').value)||6,
    fermeture_auto_ignorer_presence:document.getElementById('fermeture_auto_ignorer_presence').checked,
  };
  try{
    const r=await fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});
    const d=await r.json();
    if(d.ok){showMsg('✅ Sauvegardé ! Redémarrage...',true);setTimeout(()=>location.href='/',4000);}
    else showMsg('❌ Erreur: '+(d.error||'inconnue'),false);
  }catch{showMsg('❌ Erreur réseau',false);}
}
async function majMaintenant(){
  const s=document.getElementById('maj_statut');
  s.textContent='Vérification en cours, patientez 1 à 2 minutes...';
  try{await fetch('/api/maj',{method:'POST'});}catch{}
  setTimeout(async()=>{
    try{
      const r=await fetch('/api/config');const d=await r.json();
      document.getElementById('fw_version').textContent=d.fw_version||'?';
      s.textContent=d.maj_statut||'';
    }catch{s.textContent='Le boîtier redémarre (mise à jour en cours ?). Rechargez la page dans une minute.';}
  },30000);
}
async function resetSettings(){
  if(!confirm('Réinitialiser toute la configuration ?'))return;
  await fetch('/api/reset',{method:'POST'});
  showMsg('✅ Config effacée — redémarrage...',true);
  setTimeout(()=>location.href='/',3000);
}
let fbxPairInterval=null;
async function fbxPair(){
  const el=document.getElementById('fbxPairStatus');
  el.style.display='block';
  el.textContent='⏳ Démarrage de la demande...';
  if(fbxPairInterval) clearInterval(fbxPairInterval);
  try{
    const r=await fetch('/fbx_pair',{signal:AbortSignal.timeout(8000)});
    const d=await r.json();
    if(!d.ok){ el.textContent='❌ '+(d.error||'Échec de la demande'); return; }
  }catch{ el.textContent='❌ Erreur réseau au démarrage de l\'appairage'; return; }

  el.textContent='⏳ Rendez-vous à la Freebox et validez sur son écran (ou dans l\'appli Freebox Connect). Vous avez jusqu\'à 10 minutes.';
  fbxPairInterval=setInterval(async()=>{
    try{
      const r=await fetch('/fbx_pair_status',{signal:AbortSignal.timeout(5000)});
      const d=await r.json();
      if(d.status==='granted'){
        clearInterval(fbxPairInterval);
        el.textContent='✅ Appairage réussi ! Détection Freebox activée.';
        document.getElementById('fbx_active').checked=true;
        document.getElementById('fbxPairedInfo').style.display='block';
      }else if(d.status==='denied'){
        clearInterval(fbxPairInterval);
        el.textContent='❌ Demande refusée sur la Freebox';
      }else if(d.status==='timeout'){
        clearInterval(fbxPairInterval);
        el.textContent='⏱️ Délai dépassé (10 min) — relancez l\'appairage quand vous êtes prêt';
      }else if(d.status==='error'){
        clearInterval(fbxPairInterval);
        el.textContent='❌ Erreur pendant l\'appairage';
      }else{
        const m=Math.floor(d.elapsed_s/60), s=d.elapsed_s%60;
        el.textContent='⏳ En attente de validation sur la Freebox... ('+m+'min'+String(s).padStart(2,'0')+'s écoulées, 10 min max)';
      }
    }catch{ /* requete manquee, on reessaie au prochain tick */ }
  },3000);
}
loadSettings();
</script>
</body>
</html>
)==";

// ============================================================
//  HTML PORTAIL CAPTIF
// ============================================================
const char HTML_CAPTIVE[] PROGMEM = R"==(
<!DOCTYPE html>
<html lang="fr">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Configuration Garage</title>
<style>
*{box-sizing:border-box}
body{margin:0;background:#0f172a;color:#f1f5f9;font-family:-apple-system,sans-serif;display:flex;align-items:center;justify-content:center;min-height:100vh;padding:20px}
.card{background:#1e293b;border:1px solid #334155;border-radius:20px;padding:28px 22px;width:100%;max-width:400px}
.logo{text-align:center;font-size:2.5em;margin-bottom:8px}
h1{text-align:center;font-size:1.2em;color:#38bdf8;margin:0 0 4px}
p{text-align:center;color:#64748b;font-size:.82em;margin:0 0 20px}
label{display:block;font-size:.83em;color:#94a3b8;margin:12px 0 3px}
input{width:100%;padding:11px;background:#0f172a;border:1px solid #334155;border-radius:10px;color:#f1f5f9;font-size:.95em;outline:none}
input:focus{border-color:#38bdf8}
button{display:block;width:100%;margin-top:20px;padding:14px;background:linear-gradient(135deg,#0ea5e9,#0369a1);border:none;border-radius:12px;color:#fff;font-size:1em;font-weight:700;cursor:pointer}
.note{font-size:.75em;color:#475569;text-align:center;margin-top:14px;line-height:1.6}
</style>
</head>
<body>
<div class="card">
  <div class="logo">🚗</div>
  <h1>Configuration initiale</h1>
  <p>Connectez l'ESP à votre réseau WiFi</p>
  <form action="/save" method="POST">
    <label>Nom de cette porte</label>
    <input type="text" name="nom_porte" placeholder="Garage Voiture" value="Garage">
    <label>Réseau WiFi (SSID)</label>
    <input type="text" name="wifi_ssid" placeholder="MonWiFi" required autocomplete="off" autocapitalize="none">
    <label>Mot de passe WiFi</label>
    <input type="password" name="wifi_pass" placeholder="••••••••">
    <label>Mot de passe interface web</label>
    <input type="password" name="web_pass" placeholder="admin" value="admin">
    <label>IP téléphone 1 (détection présence)</label>
    <input type="text" name="tel1_ip" placeholder="192.168.1.50">
    <label>Numéro Free Mobile (SMS)</label>
    <input type="text" name="sms1_user" placeholder="0612345678">
    <label>Token Free Mobile</label>
    <input type="password" name="sms1_token" placeholder="••••••••••••••">
    <button type="submit">✅ Enregistrer et connecter</button>
  </form>
  <p class="note">Après validation, reconnectez à votre WiFi<br>puis accédez à <strong>http://garage-door.local</strong></p>
</div>
</body>
</html>
)==";

// ── PWA ───────────────────────────────────────────────────
const char MANIFEST_JSON[] PROGMEM = R"==({"name":"Porte Garage","short_name":"Garage","start_url":"/","display":"standalone","background_color":"#0f172a","theme_color":"#0f172a","icons":[{"src":"/icon.svg","sizes":"any","type":"image/svg+xml"}]})==";
const char SW_JS[]        PROGMEM = R"==(const C='garage-v3';self.addEventListener('install',e=>{e.waitUntil(caches.open(C).then(c=>c.addAll(['/','/settings','/manifest.json'])));self.skipWaiting();});self.addEventListener('fetch',e=>{if(e.request.url.includes('/api/'))return;e.respondWith(fetch(e.request).catch(()=>caches.match(e.request)));});)==";
const char ICON_SVG[]     PROGMEM = R"==(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100"><rect width="100" height="100" rx="20" fill="#0f172a"/><text y=".9em" font-size="80" x="10">🚗</text></svg>)==";

// ============================================================
//  ROUTES HTTP
// ============================================================
void setupRoutes() {
  server.on("/", HTTP_GET, [](){
    Serial.println("[HTTP] Requete recue : /");
    // En mode point d'acces (pas encore de config), servir directement
    // le formulaire de configuration, sans authentification (sinon la
    // fenetre d'authentification boucle puisqu'aucun web_user/web_pass
    // definitif n'a de sens tant que l'appareil n'est pas configure).
    if (apMode) { server.send_P(200,"text/html",HTML_CAPTIVE); return; }
    if(!checkAuth())return;
    server.send_P(200,"text/html",HTML_MAIN);
  });
  server.on("/settings", HTTP_GET, [](){
    if(!checkAuth())return;
    server.send_P(200,"text/html",HTML_SETTINGS);
  });
  server.on("/manifest.json", HTTP_GET, [](){
    server.send_P(200,"application/manifest+json",MANIFEST_JSON);
  });
  server.on("/sw.js", HTTP_GET, [](){
    server.sendHeader("Cache-Control","no-cache");
    server.send_P(200,"application/javascript",SW_JS);
  });
  server.on("/icon.svg", HTTP_GET, [](){
    server.send_P(200,"image/svg+xml",ICON_SVG);
  });

  server.on("/api/state", HTTP_GET, [](){
    // v3.5 : pas de checkAuth() ici - route utilisee par l'appli
    // AppInventor, dont le composant Web ne gere pas correctement
    // l'authentification HTTP Basic dans certains cas. Reste
    // accessible uniquement sur le reseau local (pas expose sur
    // Internet sans VPN).
    StaticJsonDocument<1024> doc;
    doc["state"]            = stateStr(doorState);
    doc["sensor_open"]      = sensorOpen;
    doc["sensor_closed"]    = sensorClsd;
    doc["relay_active"]     = relayActive;
    doc["quelquun_present"] = quelquUnPresent;
    doc["tel1_present"]     = tel1Present;
    doc["tel2_present"]     = tel2Present;
    doc["tel1_ip"]          = cfg.tel1_ip;
    doc["tel2_ip"]          = cfg.tel2_ip;
    doc["tel1_mac"]         = cfg.tel1_mac;
    doc["tel2_mac"]         = cfg.tel2_mac;
    doc["nom_porte"]        = cfg.nom_porte;
    doc["alerte_sent"]      = alerteSent;
    doc["rssi"]             = WiFi.RSSI();
    doc["uptime"]           = (unsigned long)(millis()/1000);
    doc["ip"]               = WiFi.localIP().toString();
    long alerteDans = -1;
    if(doorState!=DOOR_CLOSED && !quelquUnPresent && !alerteSent && porteOuvreDepuis>0){
      long delaiMS=(long)cfg.delai_alerte*60000L;
      long ecoule=(long)(millis()-porteOuvreDepuis);
      alerteDans=max(0L,delaiMS-ecoule);
    }
    doc["alerte_dans_ms"] = alerteDans;
    String out; serializeJson(doc,out);
    server.send(200,"application/json",out);
  });

  server.on("/api/trigger", HTTP_POST, [](){
    // v3.5 : idem, pas de checkAuth() ici pour la meme raison.
    triggerRelay();
    server.send(200,"application/json","{\"ok\":true}");
  });

  server.on("/fbx_pair", HTTP_GET, [](){
    if(!checkAuth())return;
    bool started = fbxPairBegin();
    StaticJsonDocument<200> doc;
    doc["ok"]     = started;
    doc["status"] = fbxPairStatus;
    if(!started) doc["error"] = "Demande d'autorisation refusee par la Freebox";
    String out; serializeJson(doc,out);
    server.send(200,"application/json",out);
  });

  server.on("/fbx_pair_status", HTTP_GET, [](){
    if(!checkAuth())return;
    StaticJsonDocument<200> doc;
    doc["status"]    = fbxPairStatus;
    doc["elapsed_s"] = (fbxPairStatus=="pending") ? (millis()-fbxPairStartedAt)/1000 : 0;
    String out; serializeJson(doc,out);
    server.send(200,"application/json",out);
  });

  server.on("/api/config", HTTP_GET, [](){
    if(!checkAuth())return;
    StaticJsonDocument<2048> doc;
    doc["nom_porte"]    = cfg.nom_porte;
    doc["wifi_ssid"]    = cfg.wifi_ssid;
    doc["tel1_ip"]      = cfg.tel1_ip;
    doc["tel2_ip"]      = cfg.tel2_ip;
    doc["delai_alerte"] = cfg.delai_alerte;
    doc["fbx_active"]   = cfg.fbx_active;
    doc["fbx_paired"]   = strlen(cfg.fbx_app_token) > 0;
    doc["tel1_mac"]     = cfg.tel1_mac;
    doc["tel2_mac"]     = cfg.tel2_mac;
    doc["sms1_user"]    = cfg.sms1_user;
    doc["ntfy_topic"]   = cfg.ntfy_topic;
    doc["maj_auto"]     = cfg.maj_auto;
    doc["fw_version"]   = FW_VERSION_STR;
    doc["maj_statut"]   = majStatut;
    doc["sms2_user"]    = cfg.sms2_user;
    doc["web_user"]     = cfg.web_user;
    doc["alerte_h_active"] = cfg.alerte_h_active;
    doc["alerte_h_heure"]  = cfg.alerte_h_heure;
    doc["alerte_h_minute"] = cfg.alerte_h_minute;
    doc["alerte_h_msg"]    = cfg.alerte_h_msg;
    doc["fermeture_auto_active"]      = cfg.fermeture_auto_active;
    doc["fermeture_auto_delai_min"]   = cfg.fermeture_auto_delai_min;
    doc["fermeture_auto_heure_debut"] = cfg.fermeture_auto_heure_debut;
    doc["fermeture_auto_heure_fin"]   = cfg.fermeture_auto_heure_fin;
    String out; serializeJson(doc,out);
    server.send(200,"application/json",out);
  });

  server.on("/api/config", HTTP_POST, [](){
    if(!checkAuth())return;
    StaticJsonDocument<2048> doc;
    if(deserializeJson(doc,server.arg("plain"))){
      server.send(400,"application/json","{\"ok\":false,\"error\":\"JSON invalide\"}");
      return;
    }
    auto copyIf=[&](const char* key,char* dst,size_t sz){
      const char* v=doc[key]|"";
      if(strlen(v)>0) strlcpy(dst,v,sz);
    };
    copyIf("nom_porte",  cfg.nom_porte,  sizeof(cfg.nom_porte));
    copyIf("wifi_ssid",  cfg.wifi_ssid,  sizeof(cfg.wifi_ssid));
    copyIf("wifi_pass",  cfg.wifi_pass,  sizeof(cfg.wifi_pass));
    copyIf("tel1_ip",    cfg.tel1_ip,    sizeof(cfg.tel1_ip));
    copyIf("tel2_ip",    cfg.tel2_ip,    sizeof(cfg.tel2_ip));
    copyIf("tel1_mac",   cfg.tel1_mac,   sizeof(cfg.tel1_mac));
    copyIf("tel2_mac",   cfg.tel2_mac,   sizeof(cfg.tel2_mac));
    if(doc.containsKey("fbx_active"))
      cfg.fbx_active = doc["fbx_active"] | false;
    copyIf("sms1_user",  cfg.sms1_user,  sizeof(cfg.sms1_user));
    if(doc.containsKey("ntfy_topic")) strlcpy(cfg.ntfy_topic, doc["ntfy_topic"] | "", sizeof(cfg.ntfy_topic));
    if(doc.containsKey("maj_auto"))   cfg.maj_auto = doc["maj_auto"] | false;
    copyIf("sms1_token", cfg.sms1_token, sizeof(cfg.sms1_token));
    copyIf("sms2_user",  cfg.sms2_user,  sizeof(cfg.sms2_user));
    copyIf("sms2_token", cfg.sms2_token, sizeof(cfg.sms2_token));
    copyIf("web_user",   cfg.web_user,   sizeof(cfg.web_user));
    copyIf("web_pass",   cfg.web_pass,   sizeof(cfg.web_pass));
    copyIf("ota_pass",   cfg.ota_pass,   sizeof(cfg.ota_pass));
    if(doc.containsKey("delai_alerte"))
      cfg.delai_alerte=doc["delai_alerte"]|5;
    // --- Alerte heure fixe (v3.4) ---
    if(doc.containsKey("alerte_h_active"))
      cfg.alerte_h_active = doc["alerte_h_active"] | false;
    if(doc.containsKey("alerte_h_heure"))
      cfg.alerte_h_heure  = doc["alerte_h_heure"] | 22;
    if(doc.containsKey("alerte_h_minute"))
      cfg.alerte_h_minute = doc["alerte_h_minute"] | 0;
    copyIf("alerte_h_msg", cfg.alerte_h_msg, sizeof(cfg.alerte_h_msg));
    // --- Fermeture automatique de securite (v3.5) ---
    if(doc.containsKey("fermeture_auto_active"))
      cfg.fermeture_auto_active = doc["fermeture_auto_active"] | false;
    if(doc.containsKey("fermeture_auto_delai_min"))
      cfg.fermeture_auto_delai_min = doc["fermeture_auto_delai_min"] | 20;
    if(doc.containsKey("fermeture_auto_heure_debut"))
      cfg.fermeture_auto_heure_debut = doc["fermeture_auto_heure_debut"] | 22;
    if(doc.containsKey("fermeture_auto_heure_fin"))
      cfg.fermeture_auto_heure_fin = doc["fermeture_auto_heure_fin"] | 6;
    if(doc.containsKey("fermeture_auto_ignorer_presence"))
      cfg.fermeture_auto_ignorer_presence = doc["fermeture_auto_ignorer_presence"] | false;
    // On ne sauvegarde PAS ici (contexte requete HTTP = crash).
    // On repond au client, puis la loop() ecrira hors contexte web.
    server.send(200,"application/json","{\"ok\":true}");
    demandeSauvegarde = true;
    demandeRestart    = true;
    demandeInstant    = millis();
  });

  // Lance la verification de mise a jour (hors contexte HTTP : voir loop)
  server.on("/api/maj", HTTP_POST, [](){
    if(!checkAuth())return;
    server.send(200,"application/json","{\"ok\":true}");
    demandeMaj = true;
  });

  server.on("/api/reset", HTTP_POST, [](){
    if(!checkAuth())return;
    // Idem : on differe l'effacement hors contexte web.
    server.send(200,"application/json","{\"ok\":true}");
    demandeReset   = true;
    demandeRestart = true;
    demandeInstant = millis();
  });

  server.on("/save", HTTP_POST, [](){
    // Protection : ne jamais ecraser un champ deja renseigne par une
    // valeur vide (evite qu'une resoumission accidentelle de ce
    // formulaire ne detruise le SSID/mot de passe WiFi deja valides).
    auto copyIfNotEmpty=[&](const char* argName, char* dst, size_t sz){
      String v = server.arg(argName);
      if (v.length() > 0) strlcpy(dst, v.c_str(), sz);
    };
    copyIfNotEmpty("nom_porte",  cfg.nom_porte,  sizeof(cfg.nom_porte));
    copyIfNotEmpty("wifi_ssid",  cfg.wifi_ssid,  sizeof(cfg.wifi_ssid));
    copyIfNotEmpty("wifi_pass",  cfg.wifi_pass,  sizeof(cfg.wifi_pass));
    copyIfNotEmpty("web_pass",   cfg.web_pass,   sizeof(cfg.web_pass));
    copyIfNotEmpty("tel1_ip",    cfg.tel1_ip,    sizeof(cfg.tel1_ip));
    copyIfNotEmpty("sms1_user",  cfg.sms1_user,  sizeof(cfg.sms1_user));
    copyIfNotEmpty("sms1_token", cfg.sms1_token, sizeof(cfg.sms1_token));
    Serial.printf("[SAVE] Recu du formulaire : wifi_ssid='%s' (%u car.), wifi_pass=%u car., nom_porte='%s'\n",
                  cfg.wifi_ssid, (unsigned)strlen(cfg.wifi_ssid),
                  (unsigned)strlen(cfg.wifi_pass), cfg.nom_porte);
    server.send(200,"text/html",
      "<html><body style='background:#0f172a;color:#4ade80;font-family:sans-serif;"
      "display:flex;align-items:center;justify-content:center;min-height:100vh;margin:0'>"
      "<div style='text-align:center'><div style='font-size:3em'>✅</div>"
      "<h2>Sauvegardé !</h2>"
      "<p style='color:#94a3b8'>Reconnectez à votre WiFi puis accédez à "
      "<strong style='color:#38bdf8'>http://garage-door.local</strong></p>"
      "</div></body></html>");
    // Sauvegarde differee hors contexte web (voir loop)
    demandeSauvegarde = true;
    demandeRestart    = true;
    demandeInstant    = millis();
  });

  server.onNotFound([](){
    Serial.printf("[HTTP] Requete recue (onNotFound) : %s\n", server.uri().c_str());
    if(apMode) server.send_P(200,"text/html",HTML_CAPTIVE);
    else server.send(404,"text/plain","404");
  });
}

// ============================================================
//  WIFI
// ============================================================
void startAPMode() {
  apMode = true;
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASS);
  dnsServer.start(53, "*", WiFi.softAPIP());
  setupRoutes();
  server.begin();
  Serial.printf("[AP] Reseau: %s  IP: %s\n",
                AP_SSID, WiFi.softAPIP().toString().c_str());
  for(int i=0;i<8;i++){ledToggle();delay(200);}
  ledOn();
}

void startSTAMode() {
  apMode = false;
  WiFi.mode(WIFI_STA);
  WiFi.hostname(HOSTNAME);

  // Scan diagnostic des réseaux visibles
  Serial.println("[SCAN] Recherche des reseaux WiFi...");
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n; i++) {
    Serial.printf("  %d: %s (%d dBm) %s\n",
                  i, WiFi.SSID(i).c_str(), WiFi.RSSI(i),
                  WiFi.BSSIDstr(i).c_str());
  }

  WiFi.begin(cfg.wifi_ssid, cfg.wifi_pass);
  Serial.printf("[WiFi] Connexion a '%s'", cfg.wifi_ssid);
  unsigned long t = millis();
  while(WiFi.status()!=WL_CONNECTED && millis()-t<20000){
    delay(400); Serial.print("."); ledToggle();
  }
  if(!WiFi.isConnected()){
    Serial.println("\n[WiFi] Echec -> AP");
    startAPMode(); return;
  }
  ledOn();
  Serial.printf("\n[WiFi] IP: %s  RSSI: %d dBm\n",
                WiFi.localIP().toString().c_str(), WiFi.RSSI());

  // --- Synchro horaire NTP (v3.4) ---
  configTime(TZ_PARIS, NTP_SERVER1, NTP_SERVER2);
  Serial.print("[NTP] Synchro heure");
  time_t now = time(nullptr);
  int essais = 0;
  while (now < 1700000000 && essais < 20) {   // < 2023 => pas encore sync
    delay(300); Serial.print("."); now = time(nullptr); essais++;
  }
  if (now >= 1700000000) {
    ntpSync = true;
    struct tm* t = localtime(&now);
    Serial.printf("\n[NTP] Heure : %02d:%02d:%02d  %02d/%02d/%04d\n",
                  t->tm_hour, t->tm_min, t->tm_sec,
                  t->tm_mday, t->tm_mon + 1, t->tm_year + 1900);
  } else {
    ntpSync = false;
    Serial.println("\n[NTP] Echec synchro (alerte heure fixe inactive)");
  }
  {
    String hn = genererHostname();
    if(MDNS.begin(hn.c_str()))
      Serial.printf("[mDNS] http://%s.local\n", hn.c_str());
    ArduinoOTA.setHostname(hn.c_str());
  }
  ArduinoOTA.setPassword(cfg.ota_pass);
  ArduinoOTA.onStart([](){Serial.println("[OTA] Demarrage...");});
  ArduinoOTA.onEnd([](){Serial.println("\n[OTA] Termine");});
  ArduinoOTA.begin();
  setupRoutes();
  server.begin();
  Serial.println("[HTTP] Serveur demarre");
  checkPresence();
}

// ============================================================
//  SETUP
// ============================================================
void setup() {
  // 1. Relais OFF en tout premier (HL-51 : INPUT+LOW = repos)
  pinMode(PIN_RELAY, INPUT);
  digitalWrite(PIN_RELAY, LOW);
  delay(100);

  // 2. Serie
  Serial.begin(115200);
  delay(200);
  Serial.println("\n=== Garage Controller v3.7 ===");
  Serial.println("=== Detection presence + SMS ===");

  // 3. GPIO
  pinMode(PIN_SENSOR_OPEN, INPUT_PULLUP);
  pinMode(PIN_SENSOR_CLSD, INPUT_PULLUP);
  pinMode(PIN_LED,         OUTPUT); ledOff();

  // 4. LittleFS
  if (!LittleFS.begin()) {
    Serial.println("[FS] Formatage...");
    LittleFS.format();
    LittleFS.begin();
  }

  // ----------------------------------------------------------
  // 5. PREMIÈRE MISE EN SERVICE (optionnel - DESACTIVE par defaut)
  // ----------------------------------------------------------
  // Pour pre-remplir la config une seule fois sans passer par le
  // portail AP, decommente le bloc ci-dessous, flashe UNE fois,
  // puis RE-COMMENTE et reflashe. Sinon, laisse commente et
  // configure via le portail WiFi "GarageDoor-Setup" au 1er boot.
  //
  // v3.5 : ce bloc etait reste actif en permanence, ce qui reecrivait
  // la config a CHAQUE boot et effacait les reglages Freebox (fbx_*)
  // saisis via l'interface web (ils ne sont pas dans ce bloc -> ils
  // repartaient a vide a chaque redemarrage). Recommente pour de bon.
  //  #define PREMIERE_MISE_EN_SERVICE
  // ----------------------------------------------------------
   #ifdef PREMIERE_MISE_EN_SERVICE
    strlcpy(cfg.wifi_ssid,  "MaisonEtage",  sizeof(cfg.wifi_ssid));
    strlcpy(cfg.wifi_pass,  "0323558272", sizeof(cfg.wifi_pass));
    strlcpy(cfg.nom_porte,  "Garage de la Maison", sizeof(cfg.nom_porte));
    strlcpy(cfg.tel1_ip,    "192.168.1.50",   sizeof(cfg.tel1_ip));
    strlcpy(cfg.sms1_user,  " 10453710",     sizeof(cfg.sms1_user));
    strlcpy(cfg.sms1_token, "Tp8QpumbMofy8b",    sizeof(cfg.sms1_token));
    strlcpy(cfg.sms2_user,  " 97216372",     sizeof(cfg.sms2_user));
    strlcpy(cfg.sms2_token, "NSao5kWg0kWkJa",    sizeof(cfg.sms2_token));
    saveConfig();
   Serial.println("[CFG] Config initiale ecrite (pense a re-commenter le bloc)");
  #endif

  // 6. Charger la config existante depuis LittleFS.
  //    - Si valide (SSID present) -> connexion WiFi (STA).
  //    - Sinon -> mode point d'acces (AP) pour configuration via portail.
  if (loadConfig()) {
    Serial.printf("[CFG] Config chargee : porte='%s', ssid='%s'\n",
                  cfg.nom_porte, cfg.wifi_ssid);
    startSTAMode();
  } else {
    Serial.println("[CFG] Pas de config valide -> mode AP (portail)");
    startAPMode();
  }

  updateDoorState();
  Serial.printf("[INIT] Etat: %s\n", stateStr(doorState));
  Serial.printf("[INIT] Config Freebox : fbx_active=%d, token=%d car., mac1='%s', mac2='%s'\n",
                cfg.fbx_active, (int)strlen(cfg.fbx_app_token), cfg.tel1_mac, cfg.tel2_mac);
}

// ============================================================
//  LOOP
// ============================================================
void loop() {
  server.handleClient();

  // --- Coupure relais : AVANT le return AP, pour qu'elle se fasse
  //     meme en mode point d'acces (sinon relais colle). ---
  if(relayActive && millis()-relayStart >= RELAY_PULSE_MS){
    relayOff();
    relayActive = false;
    Serial.println("[RELAY] Impulsion terminee");
  }

  // --- Sauvegarde / reset differes (v3.4) ---
  //     Ecriture LittleFS hors contexte requete HTTP. On attend
  //     ~300ms apres la requete pour que la reponse soit bien partie.
  if((demandeSauvegarde || demandeReset) && millis()-demandeInstant > 300){
    if(demandeReset){
      demandeReset = false;
      LittleFS.remove(CONFIG_FILE);
      Serial.println("[FS] Config effacee (reset differe)");
    }
    if(demandeSauvegarde){
      demandeSauvegarde = false;
      saveConfig();                       // contexte propre, hors web
    }
    if(demandeRestart){
      demandeRestart = false;
      Serial.println("[SYS] Redemarrage...");
      LittleFS.end();     // demontage propre : force l'ecriture definitive
      delay(1000);        // marge de securite (300ms s'est revele insuffisant
                           // sur le terrain : fichier retrouve vide au reboot)
      ESP.restart();
    }
  }

  if(apMode){
    dnsServer.processNextRequest();
    static unsigned long lastStationLog = 0;
    if(millis() - lastStationLog > 3000){
      lastStationLog = millis();
      Serial.printf("[AP] Stations connectees (radio) : %d\n", WiFi.softAPgetStationNum());
    }

    // --- Retentative automatique (v3.6) ---
    // Si une config WiFi existe (SSID enregistre) et que personne n'est
    // connecte au portail, on redemarre periodiquement pour retenter la
    // connexion au reseau. Evite de rester bloque en mode AP apres une
    // coupure de box/CPL pendant le demarrage. Pas de redemarrage tant
    // qu'un appareil est connecte au portail (configuration en cours).
    static unsigned long apDernierContact = 0;
    if(WiFi.softAPgetStationNum() > 0) apDernierContact = millis();
    if(strlen(cfg.wifi_ssid) > 0 && !demandeSauvegarde && !demandeRestart &&
       millis() - apDernierContact > AP_RETRY_MS){
      Serial.println("[AP] Config WiFi presente, personne connecte -> nouvelle tentative (redemarrage)");
      LittleFS.end();
      delay(500);
      ESP.restart();
    }
    return;
  }

  ArduinoOTA.handle();
  MDNS.update();

  updateDoorState();
  checkPresence();
  checkAlerte();
  checkFermetureAutoSecurite();
  checkAlerteHeureFixe();
  fbxPairTick();

  // --- Mise a jour du firmware (v3.7) : sur demande, ou 1 fois par nuit ---
  if (demandeMaj) { demandeMaj = false; majVerifier(); }
  if (cfg.maj_auto && ntpSync && doorState == DOOR_CLOSED) {
    time_t nowT = time(nullptr);
    struct tm* tt = localtime(&nowT);
    if (tt->tm_year >= 120 && tt->tm_hour == MAJ_HEURE && tt->tm_yday != majDernierJour) {
      majDernierJour = tt->tm_yday;
      majVerifier();
    }
  }

  // --- Watchdog WiFi : auto-recuperation apres coupure reseau (v3.5) ---
  if(!WiFi.isConnected()){
    if(wifiDisconnectedSince == 0){
      wifiDisconnectedSince = millis();
      wifiReconnectTried    = false;
      Serial.println("[WiFi-WD] Connexion perdue, chrono watchdog demarre");
    }
    unsigned long down = millis() - wifiDisconnectedSince;
    if(!wifiReconnectTried && down > WIFI_RECONNECT_DELAY_MS){
      wifiReconnectTried = true;
      Serial.println("[WiFi-WD] Coupe depuis >1 min -> tentative de reconnexion");
      WiFi.disconnect();
      WiFi.begin(cfg.wifi_ssid, cfg.wifi_pass);
    }
    if(down > WIFI_RESTART_DELAY_MS){
      Serial.println("[WiFi-WD] Coupe depuis >5 min -> redemarrage complet");
      delay(300);
      ESP.restart();
    }
  } else if(wifiDisconnectedSince != 0){
    Serial.println("[WiFi-WD] Connexion retablie, watchdog reinitialise");
    wifiDisconnectedSince = 0;
    wifiReconnectTried     = false;
  }

  // LED heartbeat si WiFi perdu
  static unsigned long lastBlink = 0;
  if(!WiFi.isConnected() && millis()-lastBlink>800){
    lastBlink = millis();
    ledToggle();
  }
}
