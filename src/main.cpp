#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <EEPROM.h>
#include <espnow.h>
#include <Wire.h>
#include <Adafruit_BME280.h>

extern "C" {
#include "user_interface.h"   // [FIX] для wifi_set_channel / wifi_get_channel
}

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
bool bmeReady = false;
volatile bool sendCompleted = false;
volatile uint8_t lastSendStatus = 0xFF;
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

bool initBME() {
    Wire.begin(D2, D1);
    Wire.setClock(400000);
    if (bme.begin(0x76, &Wire) || bme.begin(0x77, &Wire)) {
        bme.setSampling(
            Adafruit_BME280::MODE_FORCED,
            Adafruit_BME280::SAMPLING_X1,
            Adafruit_BME280::SAMPLING_X1,
            Adafruit_BME280::SAMPLING_X1,
            Adafruit_BME280::FILTER_OFF
        );
        bmeReady = true;
        return true;
    }
    bmeReady = false;
    return false;
}

// ================= ИЗМЕРЕНИЕ НАПРЯЖЕНИЯ БАТАРЕИ =================
// Wemos D1 mini: встроенный делитель R1=220к, R2=100к (коэф. 3.2)
// Добавлен внешний резистор 100к последовательно с батареей на A0.
// Итоговый коэффициент: (220 + 100 + 100) / 100 = 4.2
// Напряжение на ADC: 0..1.0 В  →  напряжение батареи: 0..4.2 В
#define BAT_ADC_PIN        A0
#define BAT_DIVIDER_RATIO  4.065f      // калибровочный коэффициент (подобрать по мультиметру)
#define BAT_SAMPLES        20        // усреднение для подавления шума ADC

float readBatteryVoltage() {
    uint32_t sum = 0;
    for (int i = 0; i < BAT_SAMPLES; i++) {
        sum += analogRead(BAT_ADC_PIN);
        delay(2);
    }
    float adc = (float)sum / BAT_SAMPLES;          // 0..1023
    float v_adc = adc / 1023.0f;                   // 0..1.0 В
    return v_adc * BAT_DIVIDER_RATIO;              // 0..4.2 В
}

void goToSleep() {
    digitalWrite(LED_PIN, HIGH);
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
    setupStartTime = millis();

    char macStr[18];
    snprintf(macStr, sizeof(macStr), "%02X:%02X:%02X:%02X:%02X:%02X",
             cfg.receiverMac[0], cfg.receiverMac[1], cfg.receiverMac[2],
             cfg.receiverMac[3], cfg.receiverMac[4], cfg.receiverMac[5]);

    String sensorBlock;
    if (bmeReady || initBME()) {
        bme.takeForcedMeasurement();
        float t = bme.readTemperature();
        float h = bme.readHumidity();
        float p = bme.readPressure() / 133.3223684f;

        sensorBlock = "<div class='card ok'><b>Текущие показания BME280:</b><br>"
                      "Температура: <b>" + String(t, 2) + " &deg;C</b><br>"
                      "Влажность: <b>" + String(h, 1) + " %</b><br>"
                      "Давление: <b>" + String(p, 1) + " мм рт. ст.</b><br>"
                      "АКБ: <b>" + String(readBatteryVoltage(), 2) + " В</b> "
                      "<a href='/' style='float:right;color:#155724;'>Обновить</a></div>";
    } else {
        sensorBlock = "<div class='card err'><b>BME280 не обнаружен!</b><br>"
                      "Проверьте подключение D1 (SCL), D2 (SDA) и 3V3. "
                      "<a href='/' style='float:right;color:#721c24;'>Повторить</a></div>";
    }

    String html = F("<!DOCTYPE html><html><head><meta charset='utf-8'>"
                    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
                    "<title>Настройка датчика</title>"
                    "<style>body{font-family:sans-serif;max-width:400px;margin:20px auto;padding:15px;background:#f4f4f9;}"
                    "h2{color:#333;margin-bottom:12px;}label{display:block;margin-top:12px;font-weight:bold;}"
                    "input{width:100%;padding:8px;margin-top:4px;box-sizing:border-box;border:1px solid #ccc;border-radius:4px;}"
                    "button{margin-top:20px;width:100%;padding:12px;background:#28a745;color:#fff;border:none;border-radius:4px;font-size:16px;cursor:pointer;}"
                    ".card{padding:12px;border-radius:6px;margin-bottom:15px;line-height:1.6;font-size:14px;}"
                    ".ok{background:#d4edda;color:#155724;border:1px solid #c3e6cb;}"
                    ".err{background:#f8d7da;color:#721c24;border:1px solid #f5c6cb;}"
                    "</style></head><body>"
                    "<h2>Датчик температуры (ESP-NOW)</h2>");

    html += sensorBlock;
    html += F("<form action='/save' method='POST'>");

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
    initBME();
    WiFi.mode(WIFI_AP);
    WiFi.softAP("RoomSensor_Setup");

    server.on("/", HTTP_GET, handleRoot);
    server.on("/save", HTTP_POST, handleSave);
    server.begin();
    setupStartTime = millis();
}

// ================== ОТПРАВКА ESP-NOW ==================
void sendSensorDataAndSleep() {
    Serial.begin(115200);
    delay(50); // [FIX] дать UART «устояться» после deep sleep
    Serial.println("\n[SENSOR] Wake up!");

    SensorPacket packet;
    packet.sensorId = cfg.sensorId;
    packet.batteryVoltage = readBatteryVoltage();

    if (initBME()) {
        bme.takeForcedMeasurement();
        packet.temperature = bme.readTemperature();
        packet.humidity    = bme.readHumidity();
        packet.pressure    = bme.readPressure() / 133.3223684f;
    } else {
        packet.temperature = -127.0f;
        packet.humidity    = -1.0f;
        packet.pressure    = -1.0f;
    }

    // [FIX] Диагностика размера пакета — должен быть 17 байт на обоих концах
    Serial.printf("[SENSOR] sizeof(SensorPacket) = %u байт\n", (unsigned)sizeof(SensorPacket));

    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();

    // [FIX] Надёжная установка канала:
    //  - wifi_set_channel() работает только когда radio активен (promiscuous ON)
    //  - НЕ выключаем promiscuous до окончания отправки — иначе канал может сброситься
    wifi_promiscuous_enable(1);
    wifi_set_channel(cfg.wifiChannel);
    delay(30); // [FIX] даём радио перестроиться на канал

    Serial.printf("[SENSOR] Target MAC: %02X:%02X:%02X:%02X:%02X:%02X | Ch(want)=%d Ch(real)=%d\n",
                  cfg.receiverMac[0], cfg.receiverMac[1], cfg.receiverMac[2],
                  cfg.receiverMac[3], cfg.receiverMac[4], cfg.receiverMac[5],
                  cfg.wifiChannel, wifi_get_channel());

    if (esp_now_init() == 0) {
        esp_now_set_self_role(ESP_NOW_ROLE_CONTROLLER);

        // [FIX] сохраняем статус в отдельную переменную, чтобы залогировать
        esp_now_register_send_cb([](uint8_t *mac, uint8_t status) {
            lastSendStatus = status;
            sendCompleted = true;
        });

        // [FIX] Явно задаём канал пира (не 0!) и роль COMBO
        esp_now_add_peer(cfg.receiverMac, ESP_NOW_ROLE_COMBO, cfg.wifiChannel, NULL, 0);
        esp_now_send(cfg.receiverMac, (uint8_t *)&packet, sizeof(packet));

        // [FIX] Увеличенный таймаут ожидания (50 → 500 мс)
        unsigned long startWait = millis();
        while (!sendCompleted && (millis() - startWait < 500)) {
            delay(1);
        }

        if (sendCompleted) {
            Serial.printf("[SENSOR] Send status: %u (%s)\n",
                          lastSendStatus,
                          lastSendStatus == 0 ? "DELIVERED" : "FAIL");
        } else {
            Serial.println("[SENSOR] Send TIMEOUT (no callback)");
        }
    } else {
        Serial.println("[SENSOR] esp_now_init() FAILED");
    }

    // [FIX] Теперь можно выключить promiscuous
    wifi_promiscuous_enable(0);

    Serial.flush();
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