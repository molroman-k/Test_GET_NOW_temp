#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <EEPROM.h>
#include <espnow.h>
#include <Wire.h>
#include <Adafruit_BME280.h>

// ================= ПИНЫ И КОНСТАНТЫ =================
#define CONFIG_BTN_PIN   D6     // Кнопка входа в режим настройки (замыкать на GND)
#define LED_PIN          LED_BUILTIN
#define EEPROM_MAGIC     0x42A5 // Метка валидности настроек в EEPROM
#define SETUP_TIMEOUT_MS 180000 // Автовыход из режима настройки через 3 минуты
// ===================================================

struct DeviceConfig {
    uint16_t magic;
    uint8_t receiverMac[6];
    uint8_t wifiChannel;
    uint8_t sensorId;
    uint16_t sleepSeconds;
};

// Структура пакета ESP-NOW (должна 1-в-1 совпадать с приёмником ESP32)
typedef struct __attribute__((packed)) {
    uint8_t sensorId;
    float temperature;
    float humidity;
    float pressure;
    float batteryVoltage;
} SensorPacket;

DeviceConfig cfg;
ESP8266WebServer server(80);
Adafruit_BME280 bme;
volatile bool sendCompleted = false;
unsigned long setupStartTime = 0;

void loadConfig() {
    EEPROM.begin(sizeof(DeviceConfig));
    EEPROM.get(0, cfg);
    if (cfg.magic != EEPROM_MAGIC) {
        cfg.magic = EEPROM_MAGIC;
        uint8_t defMac[6] = {0x24, 0x6F, 0x28, 0xAA, 0xBB, 0xCC};
        memcpy(cfg.receiverMac, defMac, 6);
        cfg.wifiChannel = 6;
        cfg.sensorId = 1;
        cfg.sleepSeconds = 60;
        EEPROM.put(0, cfg);
        EEPROM.commit();
    }
}

void saveConfig() {
    cfg.magic = EEPROM_MAGIC;
    EEPROM.put(0, cfg);
    EEPROM.commit();
}

// Заглушка измерения напряжения (позже заменим на чтение A0 с резистором 100-150 кОм)
float readBatteryVoltage() {
    return 4.20f;
}

void goToSleep() {
    digitalWrite(LED_PIN, HIGH); // Выключаем встроенный светодиод (активный LOW)
    ESP.deepSleep((uint64_t)cfg.sleepSeconds * 1000000ULL, WAKE_RF_DEFAULT);
}

bool parseMac(const String& str, uint8_t* mac) {
    int values[6];
    if (sscanf(str.c_str(), "%x:%x:%x:%x:%x:%x",
               &values[0], &values[1], &values[2],
               &values[3], &values[4], &values[5]) == 6) {
        for (int i = 0; i < 6; ++i) mac[i] = (uint8_t)values[i];
        return true;
    }
    return false;
}

void handleRoot() {
    char macStr[18];
    snprintf(macStr, sizeof(macStr), "%02X:%02X:%02X:%02X:%02X:%02X",
             cfg.receiverMac[0], cfg.receiverMac[1], cfg.receiverMac[2],
             cfg.receiverMac[3], cfg.receiverMac[4], cfg.receiverMac[5]);

    String html = F("<!DOCTYPE html><html><head><meta charset='utf-8'>"
                    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
                    "<title>Настройка датчика</title>"
                    "<style>body{font-family:sans-serif;max-width:400px;margin:20px auto;padding:15px;background:#f4f4f9;}"
                    "h2{color:#333;}label{display:block;margin-top:12px;font-weight:bold;}"
                    "input{width:100%;padding:8px;margin-top:4px;box-sizing:border-box;border:1px solid #ccc;border-radius:4px;}"
                    "button{margin-top:20px;width:100%;padding:12px;background:#28a745;color:#fff;border:none;border-radius:4px;font-size:16px;cursor:pointer;}"
                    "</style></head><body>"
                    "<h2>Датчик температуры (ESP-NOW)</h2>"
                    "<form action='/save' method='POST'>");

    html += "<label>MAC-адрес контроллера ESP32:</label>";
    html += "<input type='text' name='mac' value='" + String(macStr) + "' required>";

    html += "<label>Wi-Fi канал роутера (1-13):</label>";
    html += "<input type='number' name='ch' min='1' max='13' value='" + String(cfg.wifiChannel) + "' required>";

    html += "<label>ID датчика (1-255):</label>";
    html += "<input type='number' name='id' min='1' max='255' value='" + String(cfg.sensorId) + "' required>";

    html += "<label>Период отправки (сек):</label>";
    html += "<input type='number' name='sleep' min='10' max='3600' value='" + String(cfg.sleepSeconds) + "' required>";

    html += F("<button type='submit'>Сохранить и запустить</button></form></body></html>");
    server.send(200, "text/html", html);
}

void handleSave() {
    if (server.hasArg("mac"))   parseMac(server.arg("mac"), cfg.receiverMac);
    if (server.hasArg("ch"))    cfg.wifiChannel = constrain(server.arg("ch").toInt(), 1, 13);
    if (server.hasArg("id"))    cfg.sensorId = constrain(server.arg("id").toInt(), 1, 255);
    if (server.hasArg("sleep")) cfg.sleepSeconds = constrain(server.arg("sleep").toInt(), 10, 3600);

    saveConfig();

    String resp = F("<!DOCTYPE html><html><head><meta charset='utf-8'></head><body style='font-family:sans-serif;text-align:center;margin-top:40px;'>"
                    "<h3>Настройки сохранены!</h3><p>Датчик переходит в рабочий режим и уходит в сон.</p></body></html>");
    server.send(200, "text/html", resp);
    delay(1000);
    goToSleep();
}

void startConfigPortal() {
    pinMode(LED_PIN, OUTPUT);
    WiFi.mode(WIFI_AP);
    WiFi.softAP("RoomSensor_Setup");

    server.on("/", HTTP_GET, handleRoot);
    server.on("/save", HTTP_POST, handleSave);
    server.begin();
    setupStartTime = millis();
}

void onDataSent(uint8_t *mac_addr, uint8_t sendStatus) {
    sendCompleted = true;
}

void sendSensorDataAndSleep() {
    Wire.begin(D2, D1);
    Wire.setClock(400000);

    SensorPacket packet;
    packet.sensorId = cfg.sensorId;
    packet.batteryVoltage = readBatteryVoltage();

    if (bme.begin(0x76, &Wire) || bme.begin(0x77, &Wire)) {
        bme.setSampling(
            Adafruit_BME280::MODE_FORCED,
            Adafruit_BME280::SAMPLING_X1,
            Adafruit_BME280::SAMPLING_X1,
            Adafruit_BME280::SAMPLING_X1,
            Adafruit_BME280::FILTER_OFF
        );
        bme.takeForcedMeasurement();

        packet.temperature = bme.readTemperature();
        packet.humidity    = bme.readHumidity();
        packet.pressure    = bme.readPressure() / 133.3223684f;
    } else {
        packet.temperature = -127.0f;
        packet.humidity    = -1.0f;
        packet.pressure    = -1.0f;
    }

    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    wifi_set_channel(cfg.wifiChannel);

    if (esp_now_init() == 0) {
        esp_now_set_self_role(ESP_NOW_ROLE_CONTROLLER);
        esp_now_register_send_cb(onDataSent);
        esp_now_add_peer(cfg.receiverMac, ESP_NOW_ROLE_SLAVE, cfg.wifiChannel, NULL, 0);

        esp_now_send(cfg.receiverMac, (uint8_t *)&packet, sizeof(packet));

        unsigned long startWait = millis();
        while (!sendCompleted && (millis() - startWait < 30)) {
            delay(1);
        }
    }

    goToSleep();
}

void setup() {
    loadConfig();

    pinMode(CONFIG_BTN_PIN, INPUT_PULLUP);
    delay(20);

    if (digitalRead(CONFIG_BTN_PIN) == LOW) {
        startConfigPortal();
    } else {
        sendSensorDataAndSleep();
    }
}

void loop() {
    server.handleClient();

    static unsigned long lastBlink = 0;
    if (millis() - lastBlink > 500) {
        lastBlink = millis();
        digitalWrite(LED_PIN, !digitalRead(LED_PIN));
    }

    if (millis() - setupStartTime > SETUP_TIMEOUT_MS) {
        goToSleep();
    }
}
