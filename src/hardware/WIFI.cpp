// #include "WiFiType.h"
#include "WIFI.h"
#include "../Debug.h"
#include "../Settings.h"

AsyncWebServer server(80);

// Result of the last web upload: the /update handler answers OK only when
// the image was really written and activated.
static bool s_webUpdateOk = false;

static void handle_update_progress_cb(AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
  static bool updateOk = false;

  if (!index) {
    updateOk = false;
    s_webUpdateOk = false;
    // A failed ArduinoOTA (espota) session can leave Update "running"; then
    // begin() fails and the board used to answer OK and reboot the old image.
    if (Update.isRunning()) Update.abort();
    int cmd = (filename.indexOf("spiffs") > -1) ? U_SPIFFS : U_FLASH;
    size_t contentLen = request->contentLength();
    if (!Update.begin(contentLen > 0 ? contentLen : UPDATE_SIZE_UNKNOWN, cmd)) {
      Update.printError(Serial);
      return;
    }
    updateOk = true;
    LOG_WIFI("OTA update started: %s (%u bytes)\n", filename.c_str(), contentLen);
  }

  if (!updateOk) return;

  if (Update.write(data, len) != len) {
    Update.printError(Serial);
    updateOk = false;
    return;
  }

  if (final) {
    if (!Update.end(true)) {
      Update.printError(Serial);
      updateOk = false;
    } else {
      s_webUpdateOk = true;
      LOG_WIFI("OTA update complete: %u bytes\n", index + len);
    }
  }
}

  String WIFI::setLayOutInfo(const char* site, String extra_prop, String value){ 
    String html = site;

    if (extra_prop != "" && value != "") html.replace(extra_prop, value);
    

    html.replace("{{LOCATION}}", String(hostname));
    html.replace("{{VERSION}}", String(VERSION));

    return html;
  };


/* Message callback of WebSerial */
static void recvMsg(uint8_t *data, size_t len){
  // WebSerial.println("Received Data...");
  String d = "";
  for(int i=0; i < len; i++){
    d += char(data[i]);
  }
  // WebSerial.println(d);
}


void WIFI::init(const char* ssid, const char* password, const char* hostname, const char* static_ip) {
  strncpy(this->ssid, ssid, sizeof(this->ssid) - 1);
  this->ssid[sizeof(this->ssid) - 1] = '\0';  // Asegurarse de que esté terminado con '\0'

  strncpy(this->password, password, sizeof(this->password) - 1);
  this->password[sizeof(this->password) - 1] = '\0';  // Asegurarse de que esté terminado con '\0'

  strncpy(this->hostname, hostname, sizeof(this->hostname) - 1);
  this->hostname[sizeof(this->hostname) - 1] = '\0';  // Asegurarse de que esté terminado con '\0'

  // strncpy(this->static_ip, static_ip, sizeof(this->static_ip) - 1);
  // this->static_ip[sizeof(this->static_ip) - 1] = '\0';  // Asegurarse de que esté terminado con '\0'
}

void WIFI::setUpWebServer(bool brigeSerial){
  // mDNS is started by ArduinoOTA once the station is online (setUpOTA).
  // The old `while (!MDNS.begin())` loop could spin forever without WiFi.

  // Función para autenticación básica en todas las rutas
  // static: the route handlers below keep a reference to it after this function returns
  static auto checkAuth = [](AsyncWebServerRequest *request) {
    if (!request->authenticate(www_username, www_password)) {
      request->requestAuthentication();
      return false;
    }
    return true;
  };


  // ======================== Static Files ========================

  // server.on("/style.css", HTTP_GET, [&checkAuth](AsyncWebServerRequest *request){
  //   if(!checkAuth(request)) return;
  //   request->send(200, "text/css", STYLE_CSS);
  // });



// ======================== Routes ========================

    /*return index page which is stored in serverIndex */
  server.on("/", HTTP_GET, [&](AsyncWebServerRequest *request) {
    if(!checkAuth(request)) return;
    const String doc = setLayOutInfo(SERVER_INDEX_HTML);
    request->send(200, "text/html", doc);
  });

  server.on("/register_pallet", HTTP_POST, [&](AsyncWebServerRequest *request) {
    if(!checkAuth(request)) return;

    if (!request->hasParam("id", true)) {
      request->send(400, "text/plain", "Missing id");
      return;
    }

    // String palletId = request->arg("id");
    String id = request->getParam("id", true)->value();


    bool ok = toteIDCallback(id);
    if (!ok) {
      // No estábamos en WAITING_TOTE_ID
      request->send(409, "text/plain", "Tote not ready to receive ID.");
      return;
    }

    request->send(200, "text/plain", "Tote registered successfully.");
  });

  // ======================== Settings ========================

  server.on("/settings", HTTP_GET, [&](AsyncWebServerRequest *request) {
    if (!checkAuth(request)) return;
    String html = String(SETTINGS_HTML);
    html.replace("{{ICE_KG}}",    String(Settings::getTargetIceKg(),   2));
    html.replace("{{WATER_KG}}",  String(Settings::getTargetWaterKg(), 2));
    html.replace("{{MIN_WEIGHT}}",String(Settings::getMinWeight(),     2));
    html.replace("{{LOCATION}}",  String(hostname));
    html.replace("{{VERSION}}",   String(VERSION));
    request->send(200, "text/html", html);
  });

  server.on("/update_settings", HTTP_POST, [&](AsyncWebServerRequest *request) {
    if (!checkAuth(request)) return;
    if (!request->hasParam("ice_kg",   true) ||
        !request->hasParam("water_kg", true) ||
        !request->hasParam("min_w",    true)) {
      request->send(400, "text/plain", "Missing parameters");
      return;
    }
    const float ice   = request->getParam("ice_kg",   true)->value().toFloat();
    const float water = request->getParam("water_kg", true)->value().toFloat();
    const float minW  = request->getParam("min_w",    true)->value().toFloat();
    Settings::save(ice, water, minW);
    request->send(200, "text/plain", "Settings saved successfully.");
  });


  server.onNotFound([](AsyncWebServerRequest *request) {
      // request->send(SPIFFS, request->url(), String(), false); <------ Buen pishi hack!
      request->send(404, "text/html", "Not found: <u>'"+ request->url() + "'</u>");
  });

  // ======================== SERVER PROCESES ========================
  
  server.on("/reset", HTTP_POST, [&checkAuth](AsyncWebServerRequest *request) {
    if(!checkAuth(request)) return;
    request->send(200, "text/plain", "Resetting...");
    ESP.restart();
  });
  
  server.on("/update", HTTP_POST, [&checkAuth]( AsyncWebServerRequest *request) {
    if(!checkAuth(request)) return;
    bool hasError = Update.hasError() || !s_webUpdateOk;
    AsyncWebServerResponse *response = request->beginResponse(200, "text/plain", hasError ? "FAIL" : "OK");
    response->addHeader("Connection", "close");
    request->send(response);
    if (!hasError) {
      request->onDisconnect([]() {
        vTaskDelay(200 / portTICK_PERIOD_MS);
        ESP.restart();
      });
    }
  }, handle_update_progress_cb);

  ws.onEvent([](AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type,
                void *arg, uint8_t *data, size_t len) {
    if (type == WS_EVT_CONNECT) {
      LOG_WIFI("WebSocket client connected\n");
    } else if (type == WS_EVT_DISCONNECT) {
      LOG_WIFI("WebSocket client disconnected\n");
    }
  });

  server.addHandler(&ws);
  server.begin();
}

String WIFI::getIP(){
  String ip =  MDNS.queryHost("beer-control").toString();
  LOG_WIFI("%s\n", ip.c_str());
  return ip;
}

// Starts the connection and returns at once: the station must run (scale,
// pumps, buttons, BLE) with or without WiFi. NetLink supervises it from then
// on. The old version blocked up to ~16 s and could reboot the board 3 times.
void WIFI::connectToWiFi(){
  WiFi.persistent(false);
  WiFi.setHostname(hostname);
  WiFi.mode(WIFI_STA);
  #ifdef HAS_STATIC_IP
  WiFi.config(IP_ADDRESS, GATEWAY_ADDRESS, SUBNET_ADDRESS, IPAddress(8, 8, 8, 8));
  #endif
  WiFi.setAutoReconnect(true);
  // If several access points share the SSID, join the strongest one.
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  begin();
}

void WIFI::begin(){
  if (strlen(password) == 0) WiFi.begin(ssid);   // open network
  else WiFi.begin(ssid, password);
}

std::atomic<bool> WIFI::s_otaActive{false};

void WIFI::setUpOTA(){
  if (otaReady || !isConnected()) return;
  ArduinoOTA.setHostname(hostname);
  // Default is 1 s per chunk: too short on a lossy plant WiFi link.
  ArduinoOTA.setTimeout(10000);
  ArduinoOTA.onStart([]() {
    s_otaActive = true;
    String type = ArduinoOTA.getCommand() == U_FLASH ? "sketch" : "filesystem";
    logger.println("Start updating " + type);
  }).onEnd([]() {
    // Stay "active" until ArduinoOTA reboots the board, so the health check
    // does not mistake the time spent receiving the image for a stuck task.
    logger.println("\nEnd");
  }).onProgress([](unsigned int progress, unsigned int total) {
    LOG_WIFI("OTA Progress: %u%%\r", (progress / (total / 100)));
  }).onError([](ota_error_t error) {
    s_otaActive = false;
    LOG_ERR("OTA Error[%u]: ", error);
    if (error == OTA_AUTH_ERROR) logger.println("Auth Failed");
    else if (error == OTA_BEGIN_ERROR) logger.println("Begin Failed");
    else if (error == OTA_CONNECT_ERROR) logger.println("Connect Failed");
    else if (error == OTA_RECEIVE_ERROR) logger.println("Receive Failed");
    else if (error == OTA_END_ERROR) logger.println("End Failed");
  });
  ArduinoOTA.begin();
  otaReady = true;
}

void WIFI::loopOTA(){
  ArduinoOTA.handle();
}

bool WIFI::refreshWiFiStatus(){
  const bool connection = isConnected();
  if (connection != last_connection_state){
    last_connection_state = connection;
    return true;
  }
  return false;
}

bool WIFI::getConnectionStatus(){
  return last_connection_state;
}

bool WIFI::isConnected(){
  return WiFi.status() == WL_CONNECTED;
}

// Non-blocking. Used by NetLink only after the driver's own auto-reconnect
// has failed for a while: calling WiFi.begin() every few seconds (as before)
// aborts the association that is in progress.
void WIFI::reconnect(){
  WiFi.disconnect(false);
  begin();
}

// Last resort before rebooting: restart the WiFi driver with a clean state.
void WIFI::resetDriver(){
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  vTaskDelay(300 / portTICK_PERIOD_MS);
  connectToWiFi();
}

void WIFI::DEBUG(const char *message){
  if (!DEBUG_WIFI) return;
  char buffer[100];
  snprintf(buffer, sizeof(buffer), "[WIFI]: %s", message);
  logger.println(buffer);
}

void WIFI::ERROR(ErrorType error){
  char buffer[100];
  snprintf(buffer, sizeof(buffer), " -> WIFI]: %s", errorMessages[error].c_str());
  logger.println(buffer);
}

void WIFI::loopWS(){
  ws.cleanupClients();
}

void WIFI::broadcastWeight(float weight){
  ws.textAll(String(weight));
}



