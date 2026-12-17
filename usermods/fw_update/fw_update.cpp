/*
 * fw_update usermod
 *
 * Checks a Gitea repository for newer firmware builds of this device and installs them,
 * by button click in the Info panel or automatically.
 *
 * Repository layout (written by fw_update_build.py):  <WLED_RELEASE_NAME>/<YYMMDDHHMMSS>.bin
 * The build ID of the running firmware comes from FW_UPDATE_BUILD_ID (set by fw_update_build.py).
 */
#include "wled.h"
#include "wled_metadata.h"

#if defined(ARDUINO_ARCH_ESP32) && !defined(WLED_DISABLE_OTA)
  #define FWU_SUPPORTED
  #include <HTTPClient.h>
  #include <Update.h>
  #include <mbedtls/sha1.h>
  #include <mbedtls/version.h>
#endif

#ifndef FW_UPDATE_BUILD_ID
  #warning FW_UPDATE_BUILD_ID was not set - fw_update_build.py did not run
  #define FW_UPDATE_BUILD_ID "000000000000"
#endif

static constexpr uint8_t  FWU_MAX_BUILDS    = 10;
static constexpr size_t   FWU_ID_LEN        = 12;
static constexpr uint32_t FWU_FIRST_CHECK   = 60000;   // ms after boot
static constexpr size_t   FWU_HEAD_SIZE     = 1024;    // bytes held back for the metadata check (ESP32 offset 256 + search range 512)
static constexpr uint32_t FWU_STALL_TIMEOUT = 15000;   // ms without data before a download is aborted
static const char FWU_STATE_FILE[] PROGMEM = "/fwupd.json";

// true if s is exactly 12 digits
static bool isBuildId(const char* s) {
  if (!s) return false;
  for (size_t i = 0; i < FWU_ID_LEN; i++) if (s[i] < '0' || s[i] > '9') return false;
  return s[FWU_ID_LEN] == '\0';
}

// true if every char of s is in [A-Za-z0-9] or in extra, and s is not empty
static bool isSafeName(const char* s, const char* extra) {
  if (!s || !*s) return false;
  for (; *s; s++) if (!isalnum((unsigned char)*s) && !strchr(extra, *s)) return false;
  return true;
}

// copy text for display in the HTML Info panel: drops characters that could form markup
static void copySafeText(char* dst, size_t len, const char* src) {
  size_t j = 0;
  for (; src && *src && j + 1 < len; src++) {
    char c = *src;
    if (c == '<' || c == '>' || c == '&' || c == '"' || c == '\'' || c == '\\' || (unsigned char)c < 0x20) c = '?';
    dst[j++] = c;
  }
  dst[j] = '\0';
}

class FwUpdateUsermod : public Usermod {
  private:
    struct Build {
      char id[FWU_ID_LEN + 1];
      char sha[41];
      uint32_t size;
    };
    enum class Job : uint8_t { None, Check, Install };

    static const char _name[];
    static const char _enabled[];

    // settings
    bool enabled = false;
    bool autoInstall = false;
    uint16_t intervalMin = 60;              // 0 = only by hand
    String baseUrl = "http://192.168.90.70:3000";
    String repo = "KrX/wled-firmware";
    String branch = "main";
    String token;

    // state shown in the UI (fixed buffers: read from the web server task)
    Build builds[FWU_MAX_BUILDS];
    uint8_t buildCount = 0;
    char status[24] = "idle";
    char message[112] = "";
    char note[112] = "";                    // last install result, kept until dismissed
    char failedId[FWU_ID_LEN + 1] = "";     // never auto-installed again
    char triedId[FWU_ID_LEN + 1] = "";      // set before the reboot into a new build
    bool releaseOk = false;
    uint32_t bootTime = 0;
    uint32_t lastCheck = 0;
    bool firstCheckDone = false;

    // requests from the web server task, handled in loop()
    volatile bool reqCheck = false;
    volatile bool reqDismiss = false;
    volatile bool reqInstall = false;
    char reqInstallId[FWU_ID_LEN + 1] = "";

    // background task
    volatile bool busy = false;
    volatile bool taskDone = false;
    Job job = Job::None;
    Build target;
    bool taskOk = false;
    int taskHttp = 0;
    char taskErr[112] = "";
    Build taskBuilds[FWU_MAX_BUILDS];
    uint8_t taskCount = 0;
    bool updatePrepared = false;

    static const char* localId() { return FW_UPDATE_BUILD_ID; }

    void setStatus(const char* st, const char* msg = "") {
      strlcpy(status, st, sizeof(status));
      copySafeText(message, sizeof(message), msg);
    }

    // ---------- persistent result (/fwupd.json) ----------
    void loadState() {
      File f = WLED_FS.open(FPSTR(FWU_STATE_FILE), "r");
      if (!f) return;
      StaticJsonDocument<384> doc;
      DeserializationError err = deserializeJson(doc, f);
      f.close();
      if (err) return;
      const char* s;
      s = doc[F("try")];  if (isBuildId(s)) strlcpy(triedId, s, sizeof(triedId));
      s = doc[F("fail")]; if (isBuildId(s)) strlcpy(failedId, s, sizeof(failedId));
      s = doc[F("note")]; if (s) copySafeText(note, sizeof(note), s);
    }

    void saveState() {
      File f = WLED_FS.open(FPSTR(FWU_STATE_FILE), "w");
      if (!f) return;
      StaticJsonDocument<384> doc;
      doc[F("try")] = triedId;
      doc[F("fail")] = failedId;
      doc[F("note")] = note;
      serializeJson(doc, f);
      f.close();
    }

    // compare the build we rebooted into with the one we tried to install
    void evaluateReboot() {
      if (!triedId[0]) return;
      if (strcmp(triedId, localId()) == 0) {
        snprintf_P(note, sizeof(note), PSTR("Installed build %s"), triedId);
      } else {
        snprintf_P(note, sizeof(note), PSTR("Update to %s failed: device still runs %s"), triedId, localId());
        strlcpy(failedId, triedId, sizeof(failedId));
      }
      triedId[0] = '\0';
      saveState();
    }

    const char* newestId() const { return buildCount ? builds[0].id : ""; }

    String apiBase() const {
      String b = baseUrl;
      while (b.endsWith("/")) b.remove(b.length() - 1);
      return b + F("/api/v1/repos/") + repo;
    }

    bool settingsValid() const {
      return baseUrl.startsWith(F("http://")) && baseUrl.length() <= 128 && baseUrl.indexOf(' ') < 0
          && repo.indexOf('/') > 0 && isSafeName(repo.c_str(), "._-/")
          && isSafeName(branch.c_str(), "._-/") && (token.isEmpty() || isSafeName(token.c_str(), ""));
    }

#ifdef FWU_SUPPORTED
    void addAuth(HTTPClient& http) {
      if (token.length()) http.addHeader(F("Authorization"), String(F("token ")) + token);
    }

    void startJob(Job j) {
      job = j;
      taskOk = false;
      taskHttp = 0;
      taskErr[0] = '\0';
      busy = true;
      taskDone = false;
      if (xTaskCreate(taskEntry, "fw_update", 8192, this, 1, nullptr) != pdPASS) {
        strlcpy(taskErr, "could not start task (low memory)", sizeof(taskErr));
        taskDone = true;
      }
    }

    static void taskEntry(void* arg) {
      FwUpdateUsermod* self = static_cast<FwUpdateUsermod*>(arg);
      if (self->job == Job::Check) self->taskOk = self->runCheck();
      else                         self->taskOk = self->runInstall();
      __sync_synchronize();
      self->taskDone = true;
      vTaskDelete(nullptr);
    }

    // ---------- check (background task) ----------
    bool runCheck() {
      taskCount = 0;
      HTTPClient http;
      http.useHTTP10(true);                 // Gitea answers chunked otherwise; the stream parser needs plain bytes
      http.setConnectTimeout(3000);
      http.setTimeout(5000);
      String url = apiBase() + F("/contents/") + releaseString + F("?ref=") + branch;
      if (!http.begin(url)) { strlcpy(taskErr, "invalid URL", sizeof(taskErr)); return false; }
      addAuth(http);
      taskHttp = http.GET();
      if (taskHttp != 200) {
        if (taskHttp < 0) strlcpy(taskErr, http.errorToString(taskHttp).c_str(), sizeof(taskErr));
        else snprintf_P(taskErr, sizeof(taskErr), PSTR("HTTP %d"), taskHttp);
        http.end();
        return false;
      }

      StaticJsonDocument<128> filter;
      filter[0][F("name")] = true;
      filter[0][F("sha")]  = true;
      filter[0][F("size")] = true;
      filter[0][F("type")] = true;
      DynamicJsonDocument doc(6144);
      DeserializationError err = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter), DeserializationOption::NestingLimit(4));
      http.end();
      if (err) { snprintf_P(taskErr, sizeof(taskErr), PSTR("bad listing: %s"), err.c_str()); return false; }
      if (!doc.is<JsonArray>()) { strlcpy(taskErr, "bad listing: not a folder", sizeof(taskErr)); return false; }

      for (JsonObject e : doc.as<JsonArray>()) {
        const char* type = e[F("type")];
        const char* name = e[F("name")];
        const char* sha  = e[F("sha")];
        uint32_t size    = e[F("size")] | 0;
        if (!type || strcmp(type, "file") || !name || strlen(name) != FWU_ID_LEN + 4 || strcmp(name + FWU_ID_LEN, ".bin")) continue;
        char id[FWU_ID_LEN + 1];
        memcpy(id, name, FWU_ID_LEN);
        id[FWU_ID_LEN] = '\0';
        if (!isBuildId(id) || !sha || strlen(sha) != 40 || !isSafeName(sha, "") || size < FWU_HEAD_SIZE || size > 0x1000000) continue;
        // insert sorted, newest first, keep the newest FWU_MAX_BUILDS
        uint8_t pos = 0;
        while (pos < taskCount && strcmp(taskBuilds[pos].id, id) > 0) pos++;
        if (pos < taskCount && strcmp(taskBuilds[pos].id, id) == 0) continue;
        if (pos >= FWU_MAX_BUILDS) continue;
        uint8_t last = taskCount < FWU_MAX_BUILDS ? taskCount : FWU_MAX_BUILDS - 1;
        for (uint8_t i = last; i > pos; i--) taskBuilds[i] = taskBuilds[i - 1];
        strlcpy(taskBuilds[pos].id, id, sizeof(taskBuilds[pos].id));
        strlcpy(taskBuilds[pos].sha, sha, sizeof(taskBuilds[pos].sha));
        taskBuilds[pos].size = size;
        if (taskCount < FWU_MAX_BUILDS) taskCount++;
      }
      return true;
    }

    // ---------- install (background task) ----------
    bool runInstall() {
      HTTPClient http;
      http.setConnectTimeout(3000);
      http.setTimeout(10000);
      String url = apiBase() + F("/raw/") + releaseString + '/' + target.id + F(".bin?ref=") + branch;
      if (!http.begin(url)) { strlcpy(taskErr, "invalid URL", sizeof(taskErr)); return false; }
      addAuth(http);
      int code = http.GET();
      if (code != 200) {
        if (code < 0) strlcpy(taskErr, http.errorToString(code).c_str(), sizeof(taskErr));
        else snprintf_P(taskErr, sizeof(taskErr), PSTR("download: HTTP %d"), code);
        http.end();
        return false;
      }
      int len = http.getSize();
      if (len <= 0 || (uint32_t)len != target.size) {
        snprintf_P(taskErr, sizeof(taskErr), PSTR("size mismatch (server %d, listing %u)"), len, (unsigned)target.size);
        http.end();
        return false;
      }
      if ((uint32_t)len > ESP.getFreeSketchSpace()) {
        strlcpy(taskErr, "firmware too large for the update partition", sizeof(taskErr));
        http.end();
        return false;
      }

      uint8_t* buf = (uint8_t*)malloc(FWU_HEAD_SIZE);
      if (!buf) { strlcpy(taskErr, "out of memory", sizeof(taskErr)); http.end(); return false; }

      // git blob SHA-1 = sha1("blob <size>\0" + content); Gitea lists it as "sha"
      mbedtls_sha1_context sha;
      mbedtls_sha1_init(&sha);
      char hdr[24];
      int hdrLen = snprintf(hdr, sizeof(hdr), "blob %d", len) + 1;   // include the terminating NUL
#if MBEDTLS_VERSION_NUMBER >= 0x03000000
      mbedtls_sha1_starts(&sha);
      mbedtls_sha1_update(&sha, (const uint8_t*)hdr, hdrLen);
#else
      mbedtls_sha1_starts_ret(&sha);
      mbedtls_sha1_update_ret(&sha, (const uint8_t*)hdr, hdrLen);
#endif

      WiFiClient* stream = http.getStreamPtr();
      size_t got = 0;          // bytes received
      size_t held = 0;         // bytes in buf not yet written (only before the update has begun)
      bool begun = false;
      bool ok = true;
      uint32_t lastData = millis();

      while (got < (size_t)len) {
        size_t avail = stream->available();
        if (!avail) {
          if (!stream->connected() || millis() - lastData > FWU_STALL_TIMEOUT) {
            strlcpy(taskErr, "download interrupted", sizeof(taskErr));
            ok = false;
            break;
          }
          delay(1);
          continue;
        }
        size_t room = begun ? FWU_HEAD_SIZE : FWU_HEAD_SIZE - held;
        size_t want = std::min(std::min(avail, room), (size_t)len - got);
        int r = stream->readBytes(buf + (begun ? 0 : held), want);
        if (r <= 0) { delay(1); continue; }
        lastData = millis();
#if MBEDTLS_VERSION_NUMBER >= 0x03000000
        mbedtls_sha1_update(&sha, buf + (begun ? 0 : held), r);
#else
        mbedtls_sha1_update_ret(&sha, buf + (begun ? 0 : held), r);
#endif
        got += r;

        if (!begun) {
          held += r;
          if (held < FWU_HEAD_SIZE && got < (size_t)len) continue;
          // validate the WLED metadata before anything is written to flash
          wled_metadata_t desc;
          if (!findWledMetadata(buf, held, &desc)) {
            strlcpy(taskErr, "file has no WLED metadata", sizeof(taskErr));
            ok = false;
            break;
          }
          char err[128];
          if (!shouldAllowOTA(desc, err, sizeof(err))) {
            strlcpy(taskErr, err, sizeof(taskErr));
            ok = false;
            break;
          }
          if (!Update.begin(len)) {
            snprintf_P(taskErr, sizeof(taskErr), PSTR("begin: %s"), Update.errorString());
            ok = false;
            break;
          }
          begun = true;
          r = held;
        }
        if (Update.write(buf, r) != (size_t)r) {
          snprintf_P(taskErr, sizeof(taskErr), PSTR("write: %s"), Update.errorString());
          ok = false;
          break;
        }
      }
      http.end();
      free(buf);

      uint8_t digest[20];
#if MBEDTLS_VERSION_NUMBER >= 0x03000000
      mbedtls_sha1_finish(&sha, digest);
#else
      mbedtls_sha1_finish_ret(&sha, digest);
#endif
      mbedtls_sha1_free(&sha);

      if (ok) {
        char hex[41];
        for (int i = 0; i < 20; i++) sprintf(hex + 2 * i, "%02x", digest[i]);
        if (strcasecmp(hex, target.sha) != 0) {
          strlcpy(taskErr, "checksum mismatch", sizeof(taskErr));
          ok = false;
        }
      }
      if (!ok) {
        if (begun) Update.abort();
        return false;
      }
      // end() makes ESP-IDF verify the image before it switches the boot partition
      if (!Update.end(true)) {
        snprintf_P(taskErr, sizeof(taskErr), PSTR("verify: %s"), Update.errorString());
        return false;
      }
      return true;
    }

    // ---------- loop side ----------
    void startInstall(const char* id) {
      const Build* b = nullptr;
      for (uint8_t i = 0; i < buildCount; i++) if (strcmp(builds[i].id, id) == 0) b = &builds[i];
      if (!b) { setStatus("failed", "build is not in the list, press Check"); return; }
      if (otaLock) { setStatus("failed", "OTA is locked (Security settings)"); return; }
      if (Update.isRunning()) { setStatus("failed", "another update is running"); return; }

      target = *b;
      // same preparation as the web upload (ota_update.cpp beginOTA), except resetSegments():
      // the download is streamed with a 1 KB buffer, and a failed (auto) update must not change the lights
      #if WLED_WATCHDOG_TIMEOUT > 0
      WLED::instance().disableWatchdog();
      #endif
      UsermodManager::onUpdateBegin(true);
      strip.suspend();
      backupConfig();
      updatePrepared = true;

      char msg[48];
      snprintf_P(msg, sizeof(msg), PSTR("installing %s"), target.id);
      setStatus("downloading", msg);
      startJob(Job::Install);
    }

    void undoPrepare() {
      if (!updatePrepared) return;
      updatePrepared = false;
      strip.resume();
      UsermodManager::onUpdateBegin(false);
      #if WLED_WATCHDOG_TIMEOUT > 0
      WLED::instance().enableWatchdog();
      #endif
    }

    void handleTaskResult() {
      __sync_synchronize();
      Job j = job;
      job = Job::None;
      taskDone = false;
      busy = false;

      if (j == Job::Check) {
        if (taskOk) {
          memcpy(builds, taskBuilds, sizeof(builds));
          buildCount = taskCount;
          if (!buildCount)                               setStatus("no builds published");
          else if (strcmp(newestId(), localId()) > 0)    setStatus("update available");
          else if (strcmp(newestId(), localId()) == 0)   setStatus("up to date");
          else                                           setStatus("local is newer");

          if (autoInstall && buildCount && strcmp(newestId(), localId()) > 0 && strcmp(newestId(), failedId) != 0) {
            char id[FWU_ID_LEN + 1];
            strlcpy(id, newestId(), sizeof(id));
            startInstall(id);
          }
        } else if (taskHttp == 404) {
          buildCount = 0;
          setStatus("no builds published", "folder for this device not found");
        } else {
          setStatus(taskHttp <= 0 ? "unreachable" : "failed", taskErr);
        }
        return;
      }

      // install
      if (taskOk) {
        strlcpy(triedId, target.id, sizeof(triedId));
        note[0] = '\0';
        saveState();
        setStatus("rebooting");
        doReboot = true;
      } else {
        undoPrepare();
        strlcpy(failedId, target.id, sizeof(failedId));
        char n[sizeof(note)];
        snprintf_P(n, sizeof(n), PSTR("Update to %s failed: %s"), target.id, taskErr);
        copySafeText(note, sizeof(note), n);
        saveState();
        setStatus("failed", taskErr);
      }
    }
#endif // FWU_SUPPORTED

  public:
    void setup() override {
      bootTime = millis();
      releaseOk = isSafeName(releaseString, "._-");
      loadState();
      evaluateReboot();
#ifndef FWU_SUPPORTED
      setStatus("not supported", "needs ESP32 with OTA enabled");
#else
      if (!releaseOk) setStatus("failed", "release name has unsupported characters");
#endif
    }

    void loop() override {
#ifdef FWU_SUPPORTED
      if (taskDone) handleTaskResult();
      if (reqDismiss) {
        reqDismiss = false;
        if (note[0]) { note[0] = '\0'; saveState(); }
      }
      if (!enabled || busy || !releaseOk) return;
      if (!settingsValid()) { setStatus("failed", "check the usermod settings"); return; }

      if (reqInstall) {
        reqInstall = false;
        char id[FWU_ID_LEN + 1];
        strlcpy(id, reqInstallId, sizeof(id));
        startInstall(id);
        return;
      }
      if (!WLED_CONNECTED) return;
      uint32_t now = millis();
      bool due = reqCheck
              || (!firstCheckDone && now - bootTime >= FWU_FIRST_CHECK)
              || (firstCheckDone && intervalMin && now - lastCheck >= intervalMin * 60000UL);
      if (!due) return;
      reqCheck = false;
      firstCheckDone = true;
      lastCheck = now;
      setStatus("checking");
      startJob(Job::Check);
#endif
    }

    void addToJsonInfo(JsonObject& root) override {
      JsonObject user = root["u"];
      if (user.isNull()) user = root.createNestedObject("u");

      user.createNestedArray(F("FW build")).add(localId());
      if (!enabled) {
        user.createNestedArray(F("FW update")).add(F("disabled"));
        return;
      }
      user.createNestedArray(F("FW newest")).add(buildCount ? newestId() : "-");

      String st = status;
      if (message[0]) { st += F(": "); st += message; }
      user.createNestedArray(F("FW status")).add(st);

      if (note[0]) {
        String n = note;
        n += F(" <button class=\"btn btn-xs\" onclick=\"requestJson({fw_update:{dismiss:true}});\">Dismiss</button>");
        user.createNestedArray(F("FW last update")).add(n);
      }

      String ui;
      if (buildCount) {
        ui = F("<select id=\"fwuSel\">");
        for (uint8_t i = 0; i < buildCount; i++) {
          int c = strcmp(builds[i].id, localId());
          ui += F("<option value=\""); ui += builds[i].id; ui += F("\">"); ui += builds[i].id;
          ui += c > 0 ? F(" (newer)") : (c == 0 ? F(" (running)") : F(" (older)"));
          ui += F("</option>");
        }
        ui += F("</select> <button class=\"btn btn-xs\" onclick=\"var v=gId('fwuSel').value;"
                "if(confirm('Install build '+v+' and reboot?'))requestJson({fw_update:{install:v}});\">Install</button>");
      }
      ui += F(" <button class=\"btn btn-xs\" onclick=\"requestJson({fw_update:{check:true}});\">Check</button>");
      user.createNestedArray(F("FW install")).add(ui);
    }

    void readFromJsonState(JsonObject& root) override {
      JsonObject o = root[F("fw_update")];
      if (o.isNull()) return;
      if (o[F("check")] | false) reqCheck = true;
      if (o[F("dismiss")] | false) reqDismiss = true;
      const char* id = o[F("install")];
      if (isBuildId(id) && !reqInstall) {
        strlcpy(reqInstallId, id, sizeof(reqInstallId));
        reqInstall = true;
      }
    }

    void addToConfig(JsonObject& root) override {
      JsonObject top = root.createNestedObject(FPSTR(_name));
      top[FPSTR(_enabled)]  = enabled;
      top[F("baseUrl")]     = baseUrl;
      top[F("repo")]        = repo;
      top[F("branch")]      = branch;
      top[F("token")]       = token;
      top[F("intervalMin")] = intervalMin;
      top[F("autoInstall")] = autoInstall;
    }

    bool readFromConfig(JsonObject& root) override {
      JsonObject top = root[FPSTR(_name)];
      if (top.isNull()) return false;
      bool complete = true;
      complete &= getJsonValue(top[FPSTR(_enabled)], enabled, false);
      complete &= getJsonValue(top[F("baseUrl")], baseUrl, String(F("http://192.168.90.70:3000")));
      complete &= getJsonValue(top[F("repo")], repo, String(F("KrX/wled-firmware")));
      complete &= getJsonValue(top[F("branch")], branch, String(F("main")));
      complete &= getJsonValue(top[F("token")], token, String());
      complete &= getJsonValue(top[F("intervalMin")], intervalMin, (uint16_t)60);
      complete &= getJsonValue(top[F("autoInstall")], autoInstall, false);
      baseUrl.trim(); repo.trim(); branch.trim(); token.trim();
      if (intervalMin && intervalMin < 5) intervalMin = 5;
      return complete;
    }

    void appendConfigData(Print& s) override {
      s.print(F("addInfo('fw_update:baseUrl',1,'Gitea base URL, http only (e.g. http://192.168.90.70:3000)');"));
      s.print(F("addInfo('fw_update:repo',1,'owner/repo');"));
      s.print(F("addInfo('fw_update:token',1,'optional, read-only; stored in cfg.json, readable on the LAN');"));
      s.print(F("addInfo('fw_update:intervalMin',1,'minutes, 0 = only by hand');"));
      s.print(F("addInfo('fw_update:autoInstall',1,'install newer builds as soon as found');"));
      s.print(F("addInfo('fw_update:enabled',1,'running build ")); s.print(localId()); s.print(F("');"));
    }
};

const char FwUpdateUsermod::_name[]    PROGMEM = "fw_update";
const char FwUpdateUsermod::_enabled[] PROGMEM = "enabled";

static FwUpdateUsermod fwUpdateUsermod;
REGISTER_USERMOD(fwUpdateUsermod);
