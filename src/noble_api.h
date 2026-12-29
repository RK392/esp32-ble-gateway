#ifndef ESP_GW_NOBLE_API_H
#define ESP_GW_NOBLE_API_H

#ifndef ESP_GW_WEBSOCKET_PORT
#define ESP_GW_WEBSOCKET_PORT 8080
#endif

#define INVALID_CLIENT 255

#include <WebSocketsServer.h>
#include <ArduinoJson.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include "gw_settings.h"
#include "security.h"
#include "ble_api.h"

#define BLE_EVENT_QUEUE_SIZE 32
#define BLE_EVENT_DISCOVER_MIN_FREE 8
#define AUTH_TIMEOUT_MS 15000

struct PeripheralClient {
  BLEPeripheralID id;
  uint8_t client;
};

enum BleEventType : uint8_t {
  BLE_EVT_DISCOVER = 0,
  BLE_EVT_DISCONNECTED,
  BLE_EVT_NOTIFICATION
};

struct BleEvent {
  BleEventType type;
  BLEPeripheralID id;
  uint8_t addressType;
  int rssi;
  bool haveTxPower;
  int8_t txPower;
  bool isNotify;
  char address[18];
  char localName[36];
  char serviceUuid[37];
  char serviceUuids[4][37];
  uint8_t serviceUuidCount;
  char characteristicUuid[37];
  uint8_t *data;
  size_t dataLen;
};

typedef uint8_t Challenge[BLOCK_SIZE];

class NobleApi
{
public:
  static bool init();
  static void loop();

private:
  static bool ready;
  static Security *sec;
  static WebSocketsServer *ws;
  static Challenge challenges[WEBSOCKETS_SERVER_CLIENT_MAX];
  static uint32_t clientConnectTime[WEBSOCKETS_SERVER_CLIENT_MAX];
  static QueueHandle_t bleEventQueue;
  static volatile bool hasAuthClient;

  static void processBleEvents();
  static void handleDiscoverEvent(const BleEvent *evt);
  static void updateHasAuthClient();

  static void clientDisconnectCleanup(uint8_t client);
  static bool clientCanConnect(uint8_t client, BLEPeripheralID id);
  static bool clientConnected(uint8_t client, BLEPeripheralID id);

  static void initClient(uint8_t client);
  static void checkAuth(uint8_t client, const char *response);
  static void sendJsonMessage(JsonDocument &command, const uint8_t client);
  static void sendJsonMessage(JsonDocument &command);
  static void sendAuthMessage(const uint8_t client);
  static void sendState(const uint8_t client);
  static void sendConnected(const uint8_t client, BLEPeripheralID id);
  static void sendDisconnected(const uint8_t client, BLEPeripheralID id);
  static void sendDisconnected(const uint8_t client, BLEPeripheralID id, std::string reason);
  static void sendServices(const uint8_t client, BLEPeripheralID id, std::vector<NimBLERemoteService *> *services);
  static void sendCharacteristics(const uint8_t client, BLEPeripheralID id, std::string service, std::vector<NimBLERemoteCharacteristic *> *characteristics);
  static void sendCharacteristicValue(const uint8_t client, BLEPeripheralID id, std::string service, std::string characteristic, std::string value, bool isNotification = false);
  static void sendCharacteristicNotification(const uint8_t client, BLEPeripheralID id, std::string service, std::string characteristic, bool state);
  static void sendCharacteristicWrite(const uint8_t client, BLEPeripheralID id, std::string service, std::string characteristic);
  static void onWsEvent(uint8_t client, WStype_t type, uint8_t *payload, size_t length);
  static void onBLEDeviceFound(NimBLEAdvertisedDevice *advertisedDevice, BLEPeripheralID id);
  static void onBLEDeviceDisconnected(BLEPeripheralID id);
  static void onCharacteristicNotification(BLEPeripheralID id, std::string service, std::string characteristic, std::string data, bool isNotify);

  static PeripheralClient peripheralConnections[MAX_CLIENT_CONNECTIONS];
  static uint8_t activeConnections;
  static bool addClient(BLEPeripheralID id, uint8_t client);
  static uint8_t getClient(BLEPeripheralID id);
  static void delClient(BLEPeripheralID id);
};

#endif