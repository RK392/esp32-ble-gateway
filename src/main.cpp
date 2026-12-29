#include <Arduino.h>
#include <WiFi.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <ArduinoJson.h>

#include "gw_settings.h"
#include "web.h"
#include "noble_api.h"
#include "util.h"

#define WIFI_CONNECT_RETRY 5
#define WIFI_CONFIGURE_DNS_PORT 53
#define WIFI_CHECK_INTERVAL_MS 10000
#define WIFI_RECONNECT_INTERVAL_MS 20000
#define WIFI_RECONNECT_RESTART_MS 120000
#define AP_FALLBACK_RETRY_MS 180000

DNSServer *dnsServer = nullptr;
bool connected = false;
bool wifiStaMode = false;
uint32_t lastWifiCheckMs = 0;
uint32_t lastWifiReconnectAttemptMs = 0;
uint32_t wifiDisconnectedSinceMs = 0;
uint32_t apFallbackStartMs = 0;

bool setupWifi()
{
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);

  // we have stored wifi credentials, use them
  if (GwSettings::isConfigured()) {
    Serial.printf("Connecting to configured WiFi [%s]\n", GwSettings::getSsid());
    WiFi.setHostname(GwSettings::getName());
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(WIFI_PS_MIN_MODEM);

    uint8_t wifiResult;
    int8_t wifiRetry = WIFI_CONNECT_RETRY;
    do {
      WiFi.begin(GwSettings::getSsid(), GwSettings::getPass());
      wifiResult = WiFi.waitForConnectResult(10000);
      if (wifiResult != WL_CONNECTED && wifiRetry > 1) {
        Serial.println("Retrying to connect to WiFi");
        vTaskDelay(500 / portTICK_PERIOD_MS);
      }
      wifiRetry--;
    } while (wifiResult != WL_CONNECTED && wifiRetry > 0);

    if (wifiResult == WL_CONNECTED) {
      Serial.print("IP Address: ");
      Serial.println(WiFi.localIP());
      connected = true;
      wifiStaMode = true;
      wifiDisconnectedSinceMs = 0;
      return true;
    }

    Serial.printf("Failed to connect to configured WiFi [%s]\n", GwSettings::getSsid());
  }

  // no credentials or connect failed, setup AP
  Serial.println("Starting AP for configuration");
  wifiStaMode = false;
  apFallbackStartMs = millis();
  WiFi.softAP("ESP32GW", "87654321");
  std::string dnsName = "";
  dnsName += GwSettings::getName();
  dnsName += ".local";
  dnsServer = new DNSServer();
  dnsServer->start(WIFI_CONFIGURE_DNS_PORT, dnsName.c_str(), WiFi.softAPIP());

  return true;
}

void handleWifiWatchdog()
{
  uint32_t now = millis();
  if ((now - lastWifiCheckMs) < WIFI_CHECK_INTERVAL_MS) {
    return;
  }
  lastWifiCheckMs = now;

  if (wifiStaMode) {
    if (WiFi.status() == WL_CONNECTED) {
      if (wifiDisconnectedSinceMs != 0) {
        Serial.print("WiFi reconnected, IP Address: ");
        Serial.println(WiFi.localIP());
        wifiDisconnectedSinceMs = 0;
      }
      connected = true;
      return;
    }

    connected = false;
    if (wifiDisconnectedSinceMs == 0) {
      wifiDisconnectedSinceMs = now;
      lastWifiReconnectAttemptMs = now;
      Serial.printf("WiFi disconnected (status=%d), attempting reconnect\n", WiFi.status());
      WiFi.reconnect();
      return;
    }

    if ((now - wifiDisconnectedSinceMs) >= WIFI_RECONNECT_RESTART_MS) {
      Serial.println("WiFi still disconnected after timeout, restarting");
      ESP.restart();
      return;
    }

    if ((now - lastWifiReconnectAttemptMs) >= WIFI_RECONNECT_INTERVAL_MS) {
      lastWifiReconnectAttemptMs = now;
      Serial.printf("Retrying WiFi connection (status=%d)\n", WiFi.status());
      WiFi.disconnect(false);
      WiFi.begin(GwSettings::getSsid(), GwSettings::getPass());
    }
  } else if (GwSettings::isConfigured()) {
    // Wait before restarting if someone is actively connected to the setup AP
    if (WiFi.softAPgetStationNum() > 0) {
      apFallbackStartMs = now;
    } else if ((now - apFallbackStartMs) >= AP_FALLBACK_RETRY_MS) {
      Serial.println("AP fallback timeout elapsed, restarting to retry configured WiFi");
      ESP.restart();
    }
  }
}

bool setupWeb() {
  return WebManager::init();
}

void setup()
{
  Serial.begin(921600);
  delay(200);
  Serial.println();
  // esp_log_level_set("*", ESP_LOG_VERBOSE);
  GwSettings::init();

  setupWifi();

  setupWeb();

  bool mdnsSuccess = false;
  for (int attempt = 0; attempt < 5 && !mdnsSuccess; attempt++) {
    mdnsSuccess = MDNS.begin(GwSettings::getName());
    if (!mdnsSuccess) {
      delay(200);
    }
  }

  if (mdnsSuccess) {
    MDNS.addService("http", "tcp", ESP_GW_WEBSERVER_PORT);
  } else {
    Serial.println("MDNS start failed");
  }

  NobleApi::init();

  if (mdnsSuccess) {
    MDNS.addService("ws", "tcp", ESP_GW_WEBSOCKET_PORT);
  }

  Serial.println("Setup complete");
  meminfo();
}

void loop()
{
  handleWifiWatchdog();
  if (dnsServer != nullptr) {
    // when in configuration mode handle DNS requests
    dnsServer->processNextRequest();
  }
  NobleApi::loop();
  WebManager::loop();
  delay(1);
}