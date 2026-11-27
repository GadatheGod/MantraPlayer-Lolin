#include <ArduinoJson.h>
#include <AudioFileSourceLittleFS.h>
#include <AudioGeneratorMP3.h>
#ifdef MANTRA_SINGLE_PIN_AUDIO
#include <AudioOutputI2SNoDAC.h>
#else
#include <AudioOutputI2S.h>
#endif
#include <ESP8266WebServer.h>
#include <ESP8266WiFi.h>
#include <LittleFS.h>
#include <sys/time.h>

constexpr char trackPath[] = "/mantra.mp3";
constexpr char uploadPath[] = "/song-upload.tmp";
constexpr char settingsPath[] = "/schedule.json";
constexpr char setupPassword[] = "mantra-0720";
constexpr time_t validEpoch = 1700000000;
constexpr size_t maxSongBytes = 3000000;
constexpr size_t flashReserve = 64 * 1024;

struct Schedule {
  int morning = 7 * 60;
  int evening = 19 * 60;
  int interval = 0;
  int utcOffset = 330;
  bool enabled = true;
};

Schedule schedule;
AudioFileSourceLittleFS track;
AudioGeneratorMP3 decoder;
#ifdef MANTRA_SINGLE_PIN_AUDIO
AudioOutputI2SNoDAC audioOutput(3);
#else
AudioOutputI2S audioOutput;
#endif
ESP8266WebServer web(80);
bool storageReady;
bool setupNetwork;
bool homeConnected;
unsigned long wifiStarted;
long lastPlayedMinute = -1;
File uploadedSong;
size_t expectedBytes;
int uploadResponse;
const char *uploadMessage;

bool validSchedule(const Schedule &value) {
  return value.morning >= 0 && value.morning < 1440 &&
         value.evening >= 0 && value.evening < 1440 &&
         value.interval >= 0 && value.interval <= 1440 &&
         value.utcOffset >= -720 && value.utcOffset <= 840;
}

void loadSchedule() {
  File file = LittleFS.open(settingsPath, "r");
  JsonDocument doc;
  if (!file || deserializeJson(doc, file)) return;
  Schedule saved;
  saved.morning = doc["morning"] | saved.morning;
  saved.evening = doc["evening"] | saved.evening;
  saved.interval = doc["interval"] | saved.interval;
  saved.utcOffset = doc["utcOffset"] | saved.utcOffset;
  saved.enabled = doc["enabled"] | saved.enabled;
  if (validSchedule(saved)) schedule = saved;
}

bool saveSchedule(const Schedule &value) {
  if (!storageReady) return false;
  File file = LittleFS.open("/schedule.tmp", "w");
  if (!file) return false;
  JsonDocument doc;
  doc["morning"] = value.morning;
  doc["evening"] = value.evening;
  doc["interval"] = value.interval;
  doc["utcOffset"] = value.utcOffset;
  doc["enabled"] = value.enabled;
  const size_t written = serializeJson(doc, file);
  file.close();
  return written == measureJson(doc) && LittleFS.rename("/schedule.tmp", settingsPath);
}

void setPlaybackLed(bool playing) {
#ifdef MANTRA_SINGLE_PIN_AUDIO
  // The D1 mini LED shares LRCK. The single-pin filter only uses GPIO3.
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, playing ? LOW : HIGH);
#endif
}

bool playTrack() {
  if (decoder.isRunning()) return true;
  if (!storageReady || !track.open(trackPath)) return false;
  if (!decoder.begin(&track, &audioOutput)) {
    track.close();
    setPlaybackLed(false);
    return false;
  }
  setPlaybackLed(true);
  Serial.printf("Playback started (%lu bytes)\n", static_cast<unsigned long>(track.getSize()));
  return true;
}

void checkSchedule() {
  const time_t now = time(nullptr);
  if (!schedule.enabled || now < validEpoch) return;
  const long localMinute = now / 60 + schedule.utcOffset;
  const int minute = localMinute % 1440;
  const int elapsed = minute - schedule.morning;
  const bool due = schedule.interval == 0
      ? minute == schedule.morning || minute == schedule.evening
      : elapsed >= 0 && elapsed % schedule.interval == 0;
  if (!due || localMinute <= lastPlayedMinute || decoder.isRunning()) return;
  lastPlayedMinute = localMinute;
  if (!playTrack()) Serial.println("Scheduled playback could not open the track");
}

String formatMinute(int minute) {
  char text[6];
  snprintf(text, sizeof(text), "%02d:%02d", minute / 60, minute % 60);
  return text;
}

int parseMinute(const String &value) {
  if (value.length() != 5 || value[2] != ':') return -1;
  for (int position : {0, 1, 3, 4}) {
    if (!isDigit(value[position])) return -1;
  }
  const int hour = value.substring(0, 2).toInt();
  const int minute = value.substring(3).toInt();
  return hour < 24 && minute < 60 ? hour * 60 + minute : -1;
}

bool parseNumber(const String &text, long &value) {
  if (text.isEmpty() || text.length() > 10) return false;
  char *end;
  errno = 0;
  value = strtol(text.c_str(), &end, 10);
  return errno == 0 && end != text.c_str() && *end == '\0';
}

void redirectHome() {
  web.sendHeader("Location", "/");
  web.send(303);
}

void clearSongUpload() {
  if (uploadedSong) uploadedSong.close();
  if (storageReady && LittleFS.exists(uploadPath)) LittleFS.remove(uploadPath);
  expectedBytes = 0;
  uploadResponse = 0;
  uploadMessage = nullptr;
}

void failSongUpload(int status, const char *message) {
  clearSongUpload();
  uploadResponse = status;
  uploadMessage = message;
}

bool hasMp3Header(size_t size) {
  File file = LittleFS.open(uploadPath, "r");
  uint8_t header[10];
  if (!file || file.size() != size || file.read(header, sizeof(header)) != sizeof(header)) {
    return false;
  }
  if (memcmp(header, "ID3", 3) == 0) {
    size_t frameOffset = 0;
    for (int index = 6; index < 10; ++index) {
      if (header[index] & 0x80) return false;
      frameOffset = (frameOffset << 7) | header[index];
    }
    frameOffset += sizeof(header);
    if (header[3] == 4 && (header[5] & 0x10)) frameOffset += sizeof(header);
    if (frameOffset + 4 > size || !file.seek(frameOffset) || file.read(header, 4) != 4) {
      return false;
    }
  }
  const uint8_t bitrate = header[2] >> 4;
  return header[0] == 0xff && (header[1] & 0xe0) == 0xe0 &&
         (header[1] & 0x18) != 0x08 && (header[1] & 0x06) == 0x02 &&
         bitrate > 0 && bitrate < 15 && (header[2] & 0x0c) != 0x0c;
}

void beginSongUpload(const HTTPUpload &upload) {
  long requestedBytes;
  String filename = upload.filename;
  filename.toLowerCase();
  if (!filename.endsWith(".mp3") || !parseNumber(web.arg("size"), requestedBytes) ||
      requestedBytes < 10 || requestedBytes > static_cast<long>(maxSongBytes)) {
    failSongUpload(400, "Choose an MP3 between 10 bytes and 3 MB.");
    return;
  }
  if (decoder.isRunning()) {
    failSongUpload(409, "Stop playback before changing the song.");
    return;
  }
  FSInfo flash;
  if (!storageReady || !LittleFS.info(flash)) {
    failSongUpload(503, "Audio storage is unavailable.");
    return;
  }
  const size_t needed = requestedBytes + flashReserve;
  if (needed > flash.totalBytes - flash.usedBytes) {
    if (!LittleFS.exists(trackPath) || needed > flash.totalBytes) {
      failSongUpload(507, "Not enough flash space. Choose a smaller MP3.");
      return;
    }
    if (web.arg("replace") != "1") {
      failSongUpload(409, "Not enough room for both songs. Go back and allow removing the old song first, or choose a smaller MP3.");
      return;
    }
    if (!LittleFS.remove(trackPath)) {
      failSongUpload(500, "Could not remove the old song.");
      return;
    }
  }
  uploadedSong = LittleFS.open(uploadPath, "w");
  if (!uploadedSong) {
    failSongUpload(500, "Could not open audio storage for writing.");
    return;
  }
  expectedBytes = requestedBytes;
}

void receiveSongUpload() {
  const HTTPUpload &upload = web.upload();
  switch (upload.status) {
    case UPLOAD_FILE_START:
      if (expectedBytes || uploadResponse) {
        failSongUpload(400, "Upload one MP3 at a time.");
      } else {
        beginSongUpload(upload);
      }
      break;
    case UPLOAD_FILE_WRITE:
      if (uploadedSong &&
          (upload.totalSize + upload.currentSize > expectedBytes ||
           uploadedSong.write(upload.buf, upload.currentSize) != upload.currentSize)) {
        failSongUpload(500, "Could not write the complete song.");
      }
      break;
    case UPLOAD_FILE_END:
      if (uploadedSong) {
        uploadedSong.close();
        if (upload.totalSize != expectedBytes || !hasMp3Header(expectedBytes)) {
          failSongUpload(400, "The upload was incomplete or is not an MP3.");
        }
      }
      break;
    case UPLOAD_FILE_ABORTED:
      clearSongUpload();
      break;
  }
}

void finishSongUpload() {
  if (uploadResponse) {
    web.send(uploadResponse, "text/plain", uploadMessage);
  } else if (!expectedBytes) {
    web.send(400, "text/plain", "Choose an MP3 to upload.");
  } else if (!LittleFS.rename(uploadPath, trackPath)) {
    web.send(500, "text/plain", "Could not save the new song.");
  } else {
    Serial.printf("Song replaced (%lu bytes)\n", static_cast<unsigned long>(expectedBytes));
    redirectHome();
  }
  clearSongUpload();
}

void showHome() {
  String page;
  page.reserve(3600);
  page += F("<!doctype html><html lang='en'><meta charset='utf-8'>"
            "<meta name='viewport' content='width=device-width,initial-scale=1'>"
            "<title>Mantra player</title><style>"
            "body{font:1rem system-ui;max-width:36rem;margin:2rem auto;padding:0 1rem}"
            "label{display:block;margin:1rem 0}button,input{font:inherit}"
            "</style><h1>Mantra player</h1><p>Playback: ");
  page += decoder.isRunning() ? "Playing" : "Idle";
  page += F(" · Local time: ");
  const time_t now = time(nullptr);
  page += now >= validEpoch ? formatMinute((now / 60 + schedule.utcOffset) % 1440)
                            : String("Waiting for clock");
  page += F("</p><form method='post'><button formaction='/play'>Play once</button> "
            "<button formaction='/stop'>Stop</button></form><h2>Mantra song</h2><p>");
  page += storageReady && LittleFS.exists(trackPath) ? "MP3 ready." : "No MP3 loaded.";
  page += F("</p><form method='post' action='/song' enctype='multipart/form-data' "
            "onsubmit=\"const f=this.elements.song.files[0];"
            "if(!f||f.size&lt;10||f.size&gt;3000000){alert('Choose an MP3 up to 3 MB.');return false;}"
            "this.action='/song?size='+f.size+(this.elements.replace.checked?'&amp;replace=1':'');\">"
            "<label>New MP3 (up to 3 MB) <input required type='file' name='song' accept='.mp3,audio/mpeg'></label>"
            "<label><input type='checkbox' name='replace'> Allow removing the old song first if flash is full."
            " If interrupted, you may need to upload again.</label>"
            "<button>Upload song</button></form>"
            "<h2>Schedule</h2><form method='post' action='/schedule'>"
            "<label><input type='checkbox' name='enabled' ");
  if (schedule.enabled) page += F("checked");
  page += F("> Enable automatic playback</label>"
            "<label>First time <input required type='time' name='morning' value='");
  page += formatMinute(schedule.morning);
  page += F("'></label><label>Second time <input required type='time' name='evening' value='");
  page += formatMinute(schedule.evening);
  page += F("'></label><label>Repeat interval in minutes (0 uses both times) "
            "<input required type='number' min='0' max='1440' name='interval' value='");
  page += schedule.interval;
  page += F("'></label><label>UTC offset in minutes "
            "<input required type='number' min='-720' max='840' name='offset' value='");
  page += schedule.utcOffset;
  page += F("'></label><button>Save schedule</button></form>"
            "<form method='post' action='/clock' "
            "onsubmit='this.elements.epoch.value=Math.floor(Date.now()/1000)'>"
            "<input type='hidden' name='epoch'><p><button>Set clock from this device</button></p></form>");
  if (setupNetwork) {
    page += F("<h2>Home Wi-Fi</h2><form method='post' action='/wifi'>"
              "<label>Network name <input required name='ssid' maxlength='32'></label>"
              "<label>Password <input type='password' name='password' maxlength='63'></label>"
              "<button>Connect</button></form>");
  }
  page += F("</html>");
  web.send(200, "text/html; charset=utf-8", page);
}

void updateSchedule() {
  Schedule edited;
  edited.morning = parseMinute(web.arg("morning"));
  edited.evening = parseMinute(web.arg("evening"));
  long interval, offset;
  if (!parseNumber(web.arg("interval"), interval) || !parseNumber(web.arg("offset"), offset)) {
    web.send(400, "text/plain", "Invalid interval or UTC offset.");
    return;
  }
  edited.interval = interval;
  edited.utcOffset = offset;
  edited.enabled = web.hasArg("enabled");
  if (!validSchedule(edited)) {
    web.send(400, "text/plain", "Schedule values out of range.");
  } else if (!saveSchedule(edited)) {
    web.send(500, "text/plain", "Could not save schedule to flash.");
  } else {
    schedule = edited;
    redirectHome();
  }
}

void startSetupNetwork() {
  WiFi.mode(WIFI_AP_STA);
  setupNetwork = WiFi.softAP("Mantra-OneShot", setupPassword);
  if (setupNetwork) Serial.println("Setup Wi-Fi: Mantra-OneShot, http://192.168.4.1");
}

void checkWiFi() {
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected && !homeConnected) {
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
    Serial.printf("Home Wi-Fi: http://%s\n", WiFi.localIP().toString().c_str());
    if (setupNetwork) {
      WiFi.softAPdisconnect(true);
      setupNetwork = false;
    }
  } else if (!connected && !setupNetwork && millis() - wifiStarted >= 15000) {
    startSetupNetwork();
    wifiStarted = millis();
  }
  homeConnected = connected;
}

void setup() {
  Serial.begin(115200);
  Serial.printf("\nMantra OneShot boot: %s\n", ESP.getResetReason().c_str());
#ifdef MANTRA_SINGLE_PIN_AUDIO
  audioOutput.SetGain(0.6f);
  setPlaybackLed(false);
  Serial.println("Audio output: single-pin filter on RX (GPIO3)");
#endif
  LittleFSConfig config;
  config.setAutoFormat(false);
  LittleFS.setConfig(config);
  storageReady = LittleFS.begin();
  if (storageReady) {
    clearSongUpload();
    loadSchedule();
  }
  Serial.printf("Track: %s\n", storageReady && LittleFS.exists(trackPath) ? "ready" : "missing");
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  if (WiFi.SSID().isEmpty()) {
    startSetupNetwork();
  } else {
    WiFi.begin();
  }
  wifiStarted = millis();

  web.on("/", HTTP_GET, showHome);
  web.on("/song", HTTP_POST, finishSongUpload, receiveSongUpload);
  web.on("/schedule", HTTP_POST, updateSchedule);
  web.on("/clock", HTTP_POST, [] {
    long epoch;
    if (!parseNumber(web.arg("epoch"), epoch) || epoch < validEpoch) {
      web.send(400, "text/plain", "Invalid clock value.");
      return;
    }
    const timeval clock = {epoch, 0};
    settimeofday(&clock, nullptr);
    redirectHome();
  });
  web.on("/play", HTTP_POST, [] {
    if (playTrack()) redirectHome();
    else web.send(503, "text/plain", "Unable to start the MP3.");
  });
  web.on("/stop", HTTP_POST, [] {
    if (decoder.isRunning()) {
      decoder.stop();
      setPlaybackLed(false);
      Serial.println("Playback stopped");
    }
    redirectHome();
  });
  web.on("/wifi", HTTP_POST, [] {
    const String ssid = web.arg("ssid");
    const String password = web.arg("password");
    if (!setupNetwork || web.client().localIP() != WiFi.softAPIP()) {
      web.send(403, "text/plain", "Use the setup Wi-Fi to change networks.");
      return;
    }
    if (ssid.isEmpty() || ssid.length() > 32 || password.length() > 63 ||
        (!password.isEmpty() && password.length() < 8)) {
      web.send(400, "text/plain", "Invalid Wi-Fi name or password length.");
      return;
    }
    web.send(200, "text/plain", "Connecting. Rejoin your home Wi-Fi and use the player IP shown on serial or in your router.");
    WiFi.persistent(true);
    WiFi.begin(ssid.c_str(), password.c_str());
    WiFi.persistent(false);
  });
  web.begin();
}

void loop() {
  if (decoder.isRunning() && !decoder.loop()) {
    if (decoder.isRunning()) decoder.stop();
    setPlaybackLed(false);
    Serial.println("Playback ended");
  }
  web.handleClient();
  checkWiFi();
  checkSchedule();
}
