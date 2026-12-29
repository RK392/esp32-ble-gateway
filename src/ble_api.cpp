#include "ble_api.h"

bool BLEApi::_isReady = false;
bool BLEApi::_isScanning = false;
NimBLEScan *BLEApi::bleScan = nullptr;
BLEDeviceFound BLEApi::_cbOnDeviceFound = nullptr;
BLEDeviceEvent BLEApi::_cbOnDeviceConnected = nullptr;
BLEDeviceEvent BLEApi::_cbOnDeviceDisconnected = nullptr;
BLECharacteristicNotification BLEApi::_cbOnCharacteristicNotification = nullptr;
BLEAdvertisedDeviceCallbacks *BLEApi::_advertisedDeviceCallback = nullptr;
BLEClientCallbacks *BLEApi::_clientCallback = nullptr;
AddressTypeEntry BLEApi::addressTypes[MAX_ADDRESS_TYPES];
portMUX_TYPE BLEApi::addressTypesMux = portMUX_INITIALIZER_UNLOCKED;
NimBLEUUID BLEApi::scanServiceFilters[MAX_SCAN_SERVICE_FILTERS];
uint8_t BLEApi::scanServiceFilterCount = 0;
portMUX_TYPE BLEApi::scanFilterMux = portMUX_INITIALIZER_UNLOCKED;
SemaphoreHandle_t BLEApi::connMutex = nullptr;
NimBLEClient *BLEApi::pendingDeleteClients[MAX_CLIENT_CONNECTIONS * 2];
uint8_t BLEApi::pendingDeleteCount = 0;
BLEConnection BLEApi::connections[MAX_CLIENT_CONNECTIONS];
uint8_t BLEApi::activeConnections = 0;

class myAdvertisedDeviceCallbacks : public NimBLEAdvertisedDeviceCallbacks
{
  void onResult(NimBLEAdvertisedDevice *advertisedDevice)
  {
    BLEApi::_onDeviceFoundProxy(advertisedDevice);
  }
};

class myClientCallbacks : public NimBLEClientCallbacks
{
public:
  void onConnect(NimBLEClient *pClient)
  {
    BLEPeripheralID id = BLEApi::idFromAddress(pClient->getPeerAddress());
    Serial.printf("***** Connected to ==%s==\n", pClient->getPeerAddress().toString().c_str());
    BLEApi::_onDeviceInteractionProxy(id, true);
  }
  void onDisconnect(NimBLEClient *pClient)
  {
    BLEPeripheralID id = BLEApi::idFromAddress(pClient->getPeerAddress());
    Serial.printf("***** Disconnected from ==%s==\n", pClient->getPeerAddress().toString().c_str());
    BLEApi::_onDeviceInteractionProxy(id, false);
  }
};

/**
 * Initialize BLE API
 */
void BLEApi::init()
{
  if (!_isReady)
  {
    if (connMutex == nullptr)
    {
      connMutex = xSemaphoreCreateMutex();
    }
    for (auto i = 0; i < MAX_CLIENT_CONNECTIONS; i++)
    {
      connections[i].device = nullptr;
    }
    for (auto i = 0; i < MAX_ADDRESS_TYPES; i++)
    {
      addressTypes[i].valid = false;
      addressTypes[i].type = BLE_ADDR_PUBLIC;
      addressTypes[i].lastSeen = 0;
    }
    for (auto i = 0; i < MAX_CLIENT_CONNECTIONS * 2; i++)
    {
      pendingDeleteClients[i] = nullptr;
    }
    pendingDeleteCount = 0;
    activeConnections = 0;
    scanServiceFilterCount = 0;

    esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
    NimBLEDevice::init("ESP32BLEGW");
    NimBLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_DEFAULT);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_SCAN);
    bleScan = NimBLEDevice::getScan();
    _advertisedDeviceCallback = new myAdvertisedDeviceCallbacks();
    bleScan->setAdvertisedDeviceCallbacks(_advertisedDeviceCallback, true);
    // Callback-only mode: do not retain NimBLEAdvertisedDevice objects in RAM
    bleScan->setMaxResults(0);
    // 45ms window inside 100ms interval fits cleanly between WiFi beacons on ESP32-C3
    bleScan->setInterval(100);
    bleScan->setWindow(45);
    _clientCallback = new myClientCallbacks();
    _isReady = true;
  }
}

/**
 * Safely free disconnected NimBLEClient objects from the Arduino loop task
 * (never inside NimBLE's host task disconnect callback).
 */
void BLEApi::loop()
{
  if (!_isReady || connMutex == nullptr)
  {
    return;
  }

  NimBLEClient *toDelete[MAX_CLIENT_CONNECTIONS * 2];
  uint8_t deleteCount = 0;

  if (xSemaphoreTake(connMutex, pdMS_TO_TICKS(10)) == pdTRUE)
  {
    uint8_t writeIdx = 0;
    for (uint8_t i = 0; i < pendingDeleteCount; i++)
    {
      NimBLEClient *client = pendingDeleteClients[i];
      if (client == nullptr)
      {
        continue;
      }
      if (!client->isConnected())
      {
        toDelete[deleteCount++] = client;
      }
      else
      {
        pendingDeleteClients[writeIdx++] = client;
      }
    }
    for (uint8_t i = writeIdx; i < pendingDeleteCount; i++)
    {
      pendingDeleteClients[i] = nullptr;
    }
    pendingDeleteCount = writeIdx;
    xSemaphoreGive(connMutex);
  }

  for (uint8_t i = 0; i < deleteCount; i++)
  {
    Serial.println("Deallocating BLE client");
    NimBLEDevice::deleteClient(toDelete[i]);
    meminfo();
  }
}

/**
 * If the API is ready
 */
bool BLEApi::isReady()
{
  return _isReady;
}

/**
 * Start scanning for BLE devices
 * @param duration of the scan in seconds. If 0, it will keep scanning until stopped
 * @param active if we are performing an active (send scan requests) or passive (only listen to advertisements) scan
 */
bool BLEApi::startScan(uint32_t duration, bool active)
{
  if (!_isReady || _isScanning)
  {
    return false;
  }
  bleScan->setActiveScan(active);
  if (bleScan->start(duration, _onScanFinished, true))
  {
    _isScanning = true;
    Serial.println("BLE Scan started");
    return true;
  }
  Serial.println("BLE Scan failed to start");
  return false;
}

/**
 * Stop scanning for BLE devices
 */
bool BLEApi::stopScan()
{
  if (_isReady && _isScanning)
  {
    bleScan->stop(); // this does not call the callback onScanFinished
    bleScan->clearResults();
    _isScanning = false;
    vTaskDelay(50 / portTICK_PERIOD_MS);
    Serial.println("BLE Scan stopped");
    return true;
  }
  return false;
}

void BLEApi::setScanServiceFilters(const NimBLEUUID *uuids, uint8_t count)
{
  if (count > MAX_SCAN_SERVICE_FILTERS)
  {
    count = MAX_SCAN_SERVICE_FILTERS;
  }
  portENTER_CRITICAL(&scanFilterMux);
  for (uint8_t i = 0; i < count; i++)
  {
    scanServiceFilters[i] = uuids[i];
  }
  scanServiceFilterCount = count;
  portEXIT_CRITICAL(&scanFilterMux);
}

void BLEApi::clearScanServiceFilters()
{
  portENTER_CRITICAL(&scanFilterMux);
  scanServiceFilterCount = 0;
  portEXIT_CRITICAL(&scanFilterMux);
}

bool BLEApi::matchesScanFilter(NimBLEAdvertisedDevice *advertisedDevice)
{
  NimBLEUUID localFilters[MAX_SCAN_SERVICE_FILTERS];
  uint8_t localCount = 0;

  portENTER_CRITICAL(&scanFilterMux);
  localCount = scanServiceFilterCount;
  for (uint8_t i = 0; i < localCount; i++)
  {
    localFilters[i] = scanServiceFilters[i];
  }
  portEXIT_CRITICAL(&scanFilterMux);

  if (localCount == 0)
  {
    return true;
  }

  for (uint8_t i = 0; i < localCount; i++)
  {
    if (advertisedDevice->isAdvertisingService(localFilters[i]))
    {
      return true;
    }
  }
  return false;
}

/**
 * Set a callback for when a device is found
 */
void BLEApi::onDeviceFound(BLEDeviceFound cb)
{
  _cbOnDeviceFound = cb;
}

void BLEApi::onDeviceConnected(BLEDeviceEvent cb)
{
  _cbOnDeviceConnected = cb;
}

void BLEApi::onDeviceDisconnected(BLEDeviceEvent cb)
{
  _cbOnDeviceDisconnected = cb;
}

void BLEApi::onCharacteristicNotification(BLECharacteristicNotification cb)
{
  _cbOnCharacteristicNotification = cb;
}

/**
 * Connect to a device
 * @param id device ID (reversed MAC)
 */
bool BLEApi::connect(BLEPeripheralID id)
{
  NimBLEClient *existing = getConnection(id);
  if (existing != nullptr)
  {
    if (existing->isConnected())
    {
      return true;
    }
  }
  BLEApi::stopScan();

  uint8_t addrType = BLE_ADDR_PUBLIC;
  bool knownType = getAddressType(id, addrType);

  bool connected = false;
  int8_t retry = 2;
  log_i("Connect attempt start");
  NimBLEClient *peripheral = NimBLEDevice::createClient();
  if (peripheral == nullptr)
  {
    log_e("Failed to allocate NimBLEClient");
    return false;
  }
  peripheral->setConnectTimeout(4);
  peripheral->setConnectionParams(12, 24, 0, 600);
  do
  {
    uint8_t tryType = knownType ? addrType : ((retry == 2) ? BLE_ADDR_PUBLIC : BLE_ADDR_RANDOM);
    NimBLEAddress address = addressFromId(id, tryType);
    connected = peripheral->connect(address);
    retry--;
    if (connected)
    {
      setAddressType(id, tryType);
      peripheral->setClientCallbacks(_clientCallback);
      if (connMutex != nullptr && xSemaphoreTake(connMutex, pdMS_TO_TICKS(100)) == pdTRUE)
      {
        addConnection_locked(id, peripheral);
        xSemaphoreGive(connMutex);
      }
      log_i("Connected to [%s][%d]\n", address.toString().c_str(), retry);
    }
    else if (retry > 0)
    {
      log_i("Retry connection in 250ms");
      vTaskDelay(250 / portTICK_PERIOD_MS);
    }
  } while (!connected && retry > 0);

  if (!connected)
  {
    log_d("Removing peripheral");
    NimBLEDevice::deleteClient(peripheral);
    log_e("Could not connect to [%s]\n", idToString(id).c_str());
  }
  return connected;
}

bool BLEApi::disconnect(BLEPeripheralID id)
{
  NimBLEClient *peripheral = getConnection(id);
  if (peripheral != nullptr && peripheral->isConnected())
  {
    meminfo();
    peripheral->disconnect();
    return true;
  }
  return false;
}

std::vector<NimBLERemoteService *> *BLEApi::discoverServices(BLEPeripheralID id)
{
  NimBLEClient *peripheral = getConnection(id);
  if (peripheral != nullptr && peripheral->isConnected())
  {
    return peripheral->getServices(true);
  }
  return nullptr;
}

std::vector<NimBLERemoteCharacteristic *> *BLEApi::discoverCharacteristics(BLEPeripheralID id, std::string service)
{
  NimBLEClient *peripheral = getConnection(id);
  if (peripheral != nullptr && peripheral->isConnected())
  {
    NimBLERemoteService *remoteService = peripheral->getService(BLEUUID(service));
    if (remoteService != nullptr)
    {
      return remoteService->getCharacteristics(true);
    }
  }
  return nullptr;
}

std::string BLEApi::readCharacteristic(BLEPeripheralID id, std::string service, std::string characteristic)
{
  NimBLEClient *peripheral = getConnection(id);
  if (peripheral != nullptr && peripheral->isConnected())
  {
    NimBLERemoteService *remoteService = peripheral->getService(BLEUUID(service));
    if (remoteService != nullptr)
    {
      NimBLERemoteCharacteristic *remoteCharacteristic = remoteService->getCharacteristic(BLEUUID(characteristic));
      if (remoteCharacteristic != nullptr && remoteCharacteristic->canRead())
      {
        return remoteCharacteristic->readValue();
      }
    }
  }
  return "";
}

bool BLEApi::notifyCharacteristic(BLEPeripheralID id, std::string service, std::string characteristic, bool notify)
{
  NimBLEClient *peripheral = getConnection(id);
  if (peripheral != nullptr && peripheral->isConnected())
  {
    NimBLERemoteService *remoteService = peripheral->getService(BLEUUID(service));
    if (remoteService != nullptr)
    {
      NimBLERemoteCharacteristic *remoteCharacteristic = remoteService->getCharacteristic(BLEUUID(characteristic));
      if (remoteCharacteristic != nullptr && remoteCharacteristic->canNotify())
      {
        if (notify)
        {
          remoteCharacteristic->subscribe(true, _onCharacteristicNotification);
        }
        else
        {
          remoteCharacteristic->unsubscribe();
        }
        return true;
      }
    }
  }
  return false;
}

bool BLEApi::writeCharacteristic(BLEPeripheralID id, std::string service, std::string characteristic, uint8_t *data, size_t length, bool withoutResponse)
{
  NimBLEClient *peripheral = getConnection(id);
  if (peripheral != nullptr && peripheral->isConnected())
  {
    NimBLERemoteService *remoteService = peripheral->getService(BLEUUID(service));
    if (remoteService != nullptr)
    {
      NimBLERemoteCharacteristic *remoteCharacteristic = remoteService->getCharacteristic(BLEUUID(characteristic));
      if (remoteCharacteristic != nullptr && (remoteCharacteristic->canWrite() || remoteCharacteristic->canWriteNoResponse()))
      {
        remoteCharacteristic->writeValue(data, length, !withoutResponse);
        return true;
      }
    }
  }
  return false;
}

/**
 * DO NOT USE: Proxy method for setting up the ESP32 BLEDevice callback
 */
void BLEApi::_onDeviceFoundProxy(NimBLEAdvertisedDevice *advertisedDevice)
{
  if (!matchesScanFilter(advertisedDevice))
  {
    return;
  }
  BLEPeripheralID id = idFromAddress(advertisedDevice->getAddress());
  setAddressType(id, advertisedDevice->getAddressType());
  if (_cbOnDeviceFound)
  {
    _cbOnDeviceFound(advertisedDevice, id);
  }
}

/**
 * DO NOT USE: Proxy method for setting up the ESP32 BLEDevice connect and disconnect events
 * Runs on the NimBLE host task — must not block or call deleteClient().
 */
void BLEApi::_onDeviceInteractionProxy(BLEPeripheralID id, bool connected)
{
  if (connected)
  {
    Serial.println("***** Connect ACK");
    if (_cbOnDeviceConnected != nullptr)
    {
      _cbOnDeviceConnected(id);
    }
  }
  else
  {
    Serial.println("***** Disconnect ACK");
    bool hadConnection = false;
    if (connMutex != nullptr && xSemaphoreTake(connMutex, pdMS_TO_TICKS(50)) == pdTRUE)
    {
      NimBLEClient *peripheral = getConnection_locked(id);
      if (peripheral != nullptr)
      {
        hadConnection = true;
        peripheral->setClientCallbacks(nullptr);
        delConnection_locked(id);
        if (pendingDeleteCount < MAX_CLIENT_CONNECTIONS * 2)
        {
          pendingDeleteClients[pendingDeleteCount++] = peripheral;
        }
      }
      xSemaphoreGive(connMutex);
    }
    if (hadConnection && _cbOnDeviceDisconnected != nullptr)
    {
      _cbOnDeviceDisconnected(id);
    }
  }
}

void BLEApi::_onScanFinished(BLEScanResults results)
{
  _isScanning = false;
  bleScan->clearResults();
  Serial.println("BLE Scan stopped callback");
}

void BLEApi::_onCharacteristicNotification(NimBLERemoteCharacteristic *characteristic, uint8_t *data, size_t length, bool isNotify)
{
  if (_cbOnCharacteristicNotification != nullptr && characteristic != nullptr)
  {
    NimBLERemoteService *service = characteristic->getRemoteService();
    if (service == nullptr)
    {
      return;
    }
    NimBLEClient *client = service->getClient();
    if (client == nullptr)
    {
      return;
    }
    std::string dataStr = std::string((char *)data, length);
    _cbOnCharacteristicNotification(
        idFromAddress(client->getPeerAddress()),
        service->getUUID().to128().toString(),
        characteristic->getUUID().to128().toString(),
        dataStr,
        isNotify);
  }
}

void BLEApi::setAddressType(BLEPeripheralID id, uint8_t type)
{
  uint32_t now = millis();
  portENTER_CRITICAL(&addressTypesMux);
  int emptyIdx = -1;
  int oldestIdx = 0;
  uint32_t oldestAge = 0;

  for (int i = 0; i < MAX_ADDRESS_TYPES; i++)
  {
    if (addressTypes[i].valid && addressTypes[i].id == id)
    {
      addressTypes[i].type = type;
      addressTypes[i].lastSeen = now;
      portEXIT_CRITICAL(&addressTypesMux);
      return;
    }
    if (!addressTypes[i].valid && emptyIdx == -1)
    {
      emptyIdx = i;
    }
    else if (addressTypes[i].valid)
    {
      uint32_t age = now - addressTypes[i].lastSeen;
      if (age >= oldestAge)
      {
        oldestAge = age;
        oldestIdx = i;
      }
    }
  }

  int targetIdx = (emptyIdx != -1) ? emptyIdx : oldestIdx;
  addressTypes[targetIdx].id = id;
  addressTypes[targetIdx].type = type;
  addressTypes[targetIdx].lastSeen = now;
  addressTypes[targetIdx].valid = true;
  portEXIT_CRITICAL(&addressTypesMux);
}

bool BLEApi::getAddressType(BLEPeripheralID id, uint8_t &type)
{
  portENTER_CRITICAL(&addressTypesMux);
  for (int i = 0; i < MAX_ADDRESS_TYPES; i++)
  {
    if (addressTypes[i].valid && addressTypes[i].id == id)
    {
      type = addressTypes[i].type;
      portEXIT_CRITICAL(&addressTypesMux);
      return true;
    }
  }
  portEXIT_CRITICAL(&addressTypesMux);
  return false;
}

bool BLEApi::addConnection_locked(BLEPeripheralID id, NimBLEClient *device)
{
  if (activeConnections < MAX_CLIENT_CONNECTIONS)
  {
    for (auto i = 0; i < MAX_CLIENT_CONNECTIONS; i++)
    {
      if (connections[i].device == nullptr)
      {
        connections[i].device = device;
        connections[i].id = id;
        activeConnections++;
        return true;
      }
    }
  }
  return false;
}

NimBLEClient *BLEApi::getConnection_locked(BLEPeripheralID id)
{
  if (activeConnections > 0)
  {
    for (auto i = 0; i < MAX_CLIENT_CONNECTIONS; i++)
    {
      if (connections[i].device != nullptr && connections[i].id == id)
      {
        return connections[i].device;
      }
    }
  }
  return nullptr;
}

void BLEApi::delConnection_locked(BLEPeripheralID id)
{
  if (activeConnections > 0)
  {
    for (auto i = 0; i < MAX_CLIENT_CONNECTIONS; i++)
    {
      if (connections[i].device != nullptr && connections[i].id == id)
      {
        connections[i].device = nullptr;
        activeConnections--;
      }
    }
  }
}

NimBLEClient *BLEApi::getConnection(BLEPeripheralID id)
{
  NimBLEClient *client = nullptr;
  if (connMutex != nullptr && xSemaphoreTake(connMutex, pdMS_TO_TICKS(50)) == pdTRUE)
  {
    client = getConnection_locked(id);
    xSemaphoreGive(connMutex);
  }
  return client;
}

BLEPeripheralID BLEApi::idFromAddress(NimBLEAddress address)
{
  BLEPeripheralID peripheralUuid;
  memcpy(peripheralUuid.data(), address.getNative(), ESP_BD_ADDR_LEN);
  return peripheralUuid;
}

NimBLEAddress BLEApi::addressFromId(BLEPeripheralID id)
{
  uint8_t addrType = BLE_ADDR_PUBLIC;
  getAddressType(id, addrType);
  return addressFromId(id, addrType);
}

NimBLEAddress BLEApi::addressFromId(BLEPeripheralID id, uint8_t addrType)
{
  uint8_t address[6];
  std::reverse_copy(id.data(), id.data() + sizeof address, address);
  return NimBLEAddress(address, addrType);
}

std::string BLEApi::idToString(BLEPeripheralID id)
{
  auto size = ESP_BD_ADDR_LEN * 2 + 1;
  char res[size];
  snprintf(res, size, "%02x%02x%02x%02x%02x%02x", id[5], id[4], id[3], id[2], id[1], id[0]);
  return std::string(res);
}

BLEPeripheralID BLEApi::idFromString(const char *idStr)
{
  int data[6] = {0};
  if (sscanf(idStr, "%2x%2x%2x%2x%2x%2x", &data[5], &data[4], &data[3], &data[2], &data[1], &data[0]) != 6)
  {
    log_e("Error parsing address");
  }
  BLEPeripheralID id;
  for (size_t i = 0; i < ESP_BD_ADDR_LEN; i++)
  {
    id[i] = data[i];
  }
  return id;
}