#include "NodeCfgApi.h"
#include "../core/LogRing.h"   // Log: Serial + the RTC log ring (/api/log)

#ifdef FEATURE_REMOTE_NODES

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <WiFi.h>
#include <lwip/sockets.h>
#include <new>

#include "IngestHandler.h"                  // INGEST_TOKEN, REMOTE_STATUS_STALE_MS
#include "../utils/JsonResponse.h"        // sendJsonResponse: sized buffer or 503
#include "RequireAuth.h"
#include "WebServer.h"                      // applyNetworkForm()
#include "../core/Globals.h"                // config, shouldRestart
#include "../managers/ConfigManager.h"      // saveConfig()
#include "../nodecfg/UdpDiscovery.h"
#include "../nodecfg/UdpDiscoveryHmac.h"
#include "../managers/StorageManager.h"     // configFs()
#include "../nodes/NodeCfgStore.h"
#include "../nodes/NodeFwStore.h"           // a renamed node's rollout target
#include "../pipeline/DataPipeline.h"       // fsMutex, configMutex
#include "../sensors/RemoteIngest.h"
#include "../sensors/SensorManager.h"
#include "../sensors/plugins/RemoteNodeSensor.h"
#include "../utils/JsonIO.h"
#include "../utils/MutexGuard.h"

// ============================================================================
// Bodies
// ============================================================================
// A partial config is small, but a whole one — eight sensors, every field —
// is ~1.5 KB of JSON and arrives in more than one TCP segment, so the body is
// accumulated through _tempObject by /api/ingest's accumulateBody().
static constexpr size_t NODES_MAX_BODY = 3072;

void nodesApiBody(AsyncWebServerRequest* req, uint8_t* data, size_t len,
                       size_t index, size_t total, JsonBodyFn fn) {
    String* buf = accumulateBody(req, data, len, index, total, NODES_MAX_BODY);
    if (!buf) return;
    if (requireMutatingAuth(req)) {         // rate limit + CSRF, once, on the whole body
        JsonDocument body;
        if (deserializeJson(body, buf->c_str(), buf->length()) || !body.is<JsonObject>())
            req->send(400, "application/json", "{\"ok\":false,\"error\":\"bad json\"}");
        else
            fn(req, body);
    }
    delete buf;
}

void nodesApiSend(AsyncWebServerRequest* req, int code, const JsonDocument& doc) {
    sendJsonResponse(req, doc, code);
}

// ============================================================================
// /api/nodes/config
// ============================================================================

void handleNodesConfigGet(AsyncWebServerRequest* req) {
    const AsyncWebParameter* p = req->getParam("key");
    JsonDocument out;
    nodesApiSend(req, nodeCfgApiGet(p ? p->value().c_str() : "", out), out);
}

static void nodesConfigPost(AsyncWebServerRequest* req, JsonDocument& body) {
    JsonDocument out;
    nodesApiSend(req, nodeCfgApiPost(body.as<JsonObjectConst>(), out), out);
}

void handleNodesConfigBody(AsyncWebServerRequest* req, uint8_t* data, size_t len,
                           size_t index, size_t total) {
    nodesApiBody(req, data, len, index, total, nodesConfigPost);
}

// ============================================================================
// /api/nodes/handover — §4
// ============================================================================

void handleNodesHandoverGet(AsyncWebServerRequest* req) {
    JsonDocument out;
    char ssid[nodecfg::SSID_CAP];
    const bool active = nodeCfgHandover(ssid, nullptr);
    out["active"] = active;
    if (active) {
        out["ssid"] = (const char*)ssid;
        nodeCfgHandoverSort(out.as<JsonObject>());
    }
    nodesApiSend(req, 200, out);
}

static const char* formField(void* ctx, const char* key) {
    // as<const char*>() is null for anything that is not a string.
    return (*static_cast<JsonObjectConst*>(ctx))[key].as<const char*>();
}

/// §4 step 4: save the collector's own network config the way /save_network
/// does — the whole form when the page sent one, else only the SSID and
/// passphrase — and restart into it, exactly as that path does.
static bool handoverSwitch() {
    JsonDocument h;
    if (!nodeCfgHandoverFinish(h)) return false;
    NetworkConfig net = config.network;
    JsonObjectConst form = h["form"];
    if (!form.isNull()) applyNetworkForm(net, formField, &form);   // checked at start
    // The network the nodes were told about is the one joined, whatever the
    // form's own copy says.
    strlcpy(net.clientSSID, h["ssid"] | "", sizeof(net.clientSSID));
    strlcpy(net.clientPassword, h["pass"] | "", sizeof(net.clientPassword));
    config.network = net;
    saveConfig();
    Log.printf("[nodecfg] handover: switching to \"%s\"\n", net.clientSSID);
    requestRestart("node handover");
    restartTimer  = millis();
    return true;
}

/// Every reason is a fixed string of ours or applyNetworkForm()'s, none with
/// a quote or backslash in it, so no JSON escaping is needed.
static void handoverFail(AsyncWebServerRequest* req, int code, const char* reason) {
    char b[128];
    snprintf(b, sizeof(b), "{\"ok\":false,\"reason\":\"%s\"}", reason);
    req->send(code, "application/json", b);
}

static void nodesHandoverPost(AsyncWebServerRequest* req, JsonDocument& body) {
    const char* action = body["action"] | "";
    if (strcmp(action, "start") == 0) {
        const char* ssid = body["ssid"] | "";
        const char* pass = body["pass"] | "";
        const size_t sl = strlen(ssid), pl = strlen(pass);
        if (sl == 0 || sl >= nodecfg::SSID_CAP) { handoverFail(req, 400, "ssid is required (1-32 characters)"); return; }
        // What a WiFi node's validator (§1.2 net.next.pass) would refuse, refused
        // here, before every node is handed it.
        if (pl != 0 && (pl < 8 || pl > 63)) { handoverFail(req, 400, "pass must be 8-63 characters, or empty for an open network"); return; }
        JsonVariantConst form = body["form"];
        if (!form.isNull()) {
            JsonObjectConst fo = form.as<JsonObjectConst>();
            NetworkConfig scratch = config.network;
            const char* err = fo.isNull() ? "form must be an object"
                                          : applyNetworkForm(scratch, formField, &fo);
            // All strings, as the form posts them (§4.1): formField() reads
            // any other value as absent, so a `"useStaticIP": true` would be
            // dropped at the switch, not refused here.
            for (JsonPairConst kv : fo)
                if (!kv.value().is<const char*>()) err = "form values must be strings";
            if (err) { handoverFail(req, 400, err); return; }
        }
        if (!nodeCfgHandoverStart(ssid, pass, form)) { handoverFail(req, 500, "could not save the handover"); return; }
    } else if (strcmp(action, "switch") == 0) {
        if (!handoverSwitch()) { handoverFail(req, 409, "no handover in progress"); return; }
    } else if (strcmp(action, "cancel") == 0) {
        if (!nodeCfgHandoverCancel()) { handoverFail(req, 503, "busy, try again"); return; }
    } else {
        handoverFail(req, 400, "unknown action");
        return;
    }
    req->send(200, "application/json", "{\"ok\":true}");
}

void handleNodesHandoverBody(AsyncWebServerRequest* req, uint8_t* data, size_t len,
                             size_t index, size_t total) {
    nodesApiBody(req, data, len, index, total, nodesHandoverPost);
}

// ============================================================================
// loop()
// ============================================================================

/// §3.1: answer a signed "ESPL?" broadcast with our HTTP port, so a WiFi node
/// whose configured host stopped answering (or that just changed network)
/// finds the collector again. A plain non-blocking lwIP socket polled from
/// loop(): no task, no library, a few queries a day.
static int      s_udp       = -1;
static uint32_t s_udpRetry  = 0;

static void discoveryTick() {
    if (s_udp < 0) {
        if (WiFi.getMode() == WIFI_OFF || (int32_t)(millis() - s_udpRetry) < 0) return;
        s_udpRetry = millis() + 5000;
        const int s = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s < 0) return;
        const int one = 1;
        lwip_setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
        sockaddr_in a = {};
        a.sin_family      = AF_INET;
        a.sin_port        = htons(nodecfg::udpdisc::DISCOVERY_PORT);
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        if (lwip_bind(s, (sockaddr*)&a, sizeof(a)) != 0) { lwip_close(s); return; }
        s_udp = s;
    }
    namespace ud = nodecfg::udpdisc;
    for (int k = 0; k < 4; k++) {                // a few per pass; the rest wait
        uint8_t     buf[ud::QUERY_LEN + 8];
        sockaddr_in from;
        socklen_t   fl = sizeof(from);
        const int n = lwip_recvfrom(s_udp, buf, sizeof(buf), MSG_DONTWAIT, (sockaddr*)&from, &fl);
        if (n <= 0) break;
        uint8_t nonce[ud::NONCE_LEN];
        char    name[ud::NAME_LEN + 1];
        if (!ud::parseQuery(buf, (size_t)n, INGEST_TOKEN, ud::udpdiscHmacSha256, nonce, name))
            continue;
        // §3.1: the reply names the address it is sent from — ours on the
        // network the query came in on (our own AP, or the STA side).
        const IPAddress peer(from.sin_addr.s_addr);
        // The STA side is asked first: should our AP's subnet overlap the
        // home network's, the node on the home network still gets the
        // address it can reach.
        IPAddress self = WiFi.localIP();
        const uint32_t sm = (uint32_t)WiFi.subnetMask();
        const bool onSta = (uint32_t)self != 0 &&
                           ((uint32_t)peer & sm) == ((uint32_t)self & sm);
        if (!onSta && (WiFi.getMode() & WIFI_AP) && WiFi.softAPIP() != IPAddress((uint32_t)0)) {
            const uint32_t m = (uint32_t)WiFi.softAPSubnetMask();
            if (((uint32_t)peer & m) == ((uint32_t)WiFi.softAPIP() & m)) self = WiFi.softAPIP();
        }
        if ((uint32_t)self == 0) continue;
        const uint8_t selfIp[ud::IP_LEN] = { self[0], self[1], self[2], self[3] };
        uint8_t reply[ud::REPLY_LEN];
        // Port 80: the web server (and /api/ingest) is AsyncWebServer server(80).
        if (ud::buildReply(reply, nonce, 80, selfIp, INGEST_TOKEN, ud::udpdiscHmacSha256))
            lwip_sendto(s_udp, reply, sizeof(reply), 0, (sockaddr*)&from, fl);
    }
}

/// A renamed node's `remote` sensors listen for the new name, in the file and
/// in the running plugin. Without this the node's readings stopped being drained
/// until somebody thought to edit the sensor as well.
/// False when it should be tried again.
static bool sensorsFollow(const char* from, const char* to) {
    fs::FS* cfs = configFs();
    if (!cfs) return false;
    static const char PATH[] = "/platform_config.json";
    JsonDocument doc;
    if (!jsonFromFileLocked(*cfs, PATH, doc, fsMutex)) return false;
    JsonArray sensors = doc["sensors"];
    auto nodeOf = [](JsonObjectConst s) -> const char* {
        return strcmp(s["type"] | "", "remote") ? "" : (s["node"] | (s["id"] | ""));
    };
    // A sensor for the new name is already there: a second would only report
    // every reading twice. Or an earlier try wrote the file and then could not
    // get configMutex — so the running plugins below are seen to either way.
    bool have = false, any = false;
    for (JsonObjectConst s : sensors)
        if (strcmp(nodeOf(s), to) == 0) have = true;
    if (!have) {
        for (JsonObject s : sensors) {
            if (strcmp(nodeOf(s), from) != 0) continue;
            s["node"] = to;
            any = true;
        }
        if (!any) return true;
        if (!jsonToFileAtomic(*cfs, PATH, doc.as<JsonVariantConst>(), fsMutex)) return false;
    }
    {
        // SensorTask reads the plugins under this.
        MutexGuard g(configMutex, pdMS_TO_TICKS(3000));
        if (configMutex && !g.isLocked()) return false;
        for (JsonObjectConst s : sensors) {
            if (strcmp(nodeOf(s), to) != 0) continue;
            ISensor* p = sensorManager.getById(s["id"] | "");
            if (p && strcmp(p->getType(), "remote") == 0)
                static_cast<RemoteNodeSensor*>(p)->follow(to);
        }
    }
    Log.printf("[nodecfg] node \"%s\" is now \"%s\"; its sensor follows\n", from, to);
    return true;
}

static void renameTick() {
    static char     from[nodecfg::NODE_NAME_MAX + 1], to[nodecfg::NODE_NAME_MAX + 1];
    static uint8_t  tries = 0;            // left for the rename in hand, 0 = none
    static uint32_t nextMs = 0;
    if (!tries) {
        bool espnow = false;
        if (!nodeCfgTakeRename(espnow, from, to)) return;
        tries  = 6;
        nextMs = millis();
        // An ESP-NOW node's firmware target goes by its number. A WiFi node may
        // carry the same name, and its target is not this one's to move.
        if (!espnow) nodeFwRenamed(from, to);
    }
    if ((int32_t)(millis() - nextMs) < 0) return;
    if (sensorsFollow(from, to)) {
        remoteIngest.renameNode(from, to);
        tries = 0;
    } else if (--tries == 0) {
        Log.printf("[nodecfg] could not update the sensor of \"%s\": set its node to \"%s\"\n",
                   from, to);
    } else {
        nextMs = millis() + 10000;
    }
}

void nodeCfgApiTick() {
    discoveryTick();
    renameTick();

    // §4 step 4: switch by itself once no node that can follow is still
    // pending. Checked every couple of seconds, not every pass.
    static uint32_t s_nextHo = 0;
    if ((int32_t)(millis() - s_nextHo) < 0) return;
    s_nextHo = millis() + 2000;
    uint32_t since = 0;
    if (shouldRestart || !nodeCfgHandover(nullptr, &since)) return;
    if (ncr::hoAutoSwitch(true, nodeCfgHandoverSort(JsonObject()), millis() - since)) handoverSwitch();
}

#endif  // FEATURE_REMOTE_NODES
