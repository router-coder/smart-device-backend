#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <SPI.h>
#include <WiFiManager.h>
#include <Preferences.h>

// --- НАСТРОЙКИ ПО УМОЛЧАНИЮ ---
// Адрес бэкенда БЕЗ параметра ?text=...
// Пример: http://188.120.254.139:8000/command
const char* DEFAULT_BACKEND_URL = "http://188.120.254.139:8000/command";
const char* AP_NAME = "AI_Terminal_Setup";
const char* AP_PASSWORD = ""; // пусто = открытая точка доступа; можно задать "12345678"

// --- ПИНЫ ---
#define TFT_CS 15
#define TFT_RST 4
#define TFT_DC 2
#define RESET_BUTTON_PIN 0   // встроенная кнопка BOOT на многих платах
#define MIC_PIN 34           // MAX4466 OUT -> GPIO34 (ADC1, работает при включённом Wi-Fi)

// --- ГОЛОСОВАЯ ЗАПИСЬ ---
#define SAMPLE_RATE 8000        // Гц (8 кГц достаточно для речи, faster-whisper ресемплирует сам)
#define RECORD_SECONDS 5        // длительность одной записи
#define RECORD_SAMPLES (SAMPLE_RATE * RECORD_SECONDS)
static int16_t* audioBuffer = NULL; // буфер PCM 16 бит (~80 КБ в RAM)

Adafruit_ST7789 tft = Adafruit_ST7789(TFT_CS, TFT_DC, TFT_RST);
WebServer server(80);
WiFiManager wm;
Preferences prefs;

String deviceToken = "";
String backendUrl = DEFAULT_BACKEND_URL;

// Кастомные поля портала настройки
WiFiManagerParameter customToken("token", "Токен устройства", "", 64);
WiFiManagerParameter customBackend("backend", "Адрес бэкенда", DEFAULT_BACKEND_URL, 128);

// --- ПРОТОТИПЫ ---
String urlDecode(String str);
String urlEncode(String str);
String buildBackendUrl(String textCommand);
void sendToBackend(String textCommand);
void runLocalCountdown(int totalSeconds);
void runLocalClock(long epochUtc, long offsetSeconds);
void updateDisplay(String title, String message, uint16_t color);
void showIdleScreen();
void saveParamsCallback();
void configModeCallback(WiFiManager *myWiFiManager);
void eraseAllSettings();
static bool voiceBusy = false; // защита от повторного входа (объявлена до использования)
void checkResetButton();
void checkBootReset();
void ensureWiFiConnected();
bool recordAudio();
size_t buildWav(uint8_t* out, size_t outSize);
void sendVoiceToBackend();

// --- HTML-СТРАНИЦА ---
const char HTML_PAGE[] PROGMEM = R"=====(
<!DOCTYPE html>
<html>
<head>
    <meta charset='UTF-8'>
    <meta name='viewport' content='width=device-width, initial-scale=1.0'>
    <title>ESP32 Terminal</title>
    <style>
        body { font-family: Arial, sans-serif; text-align: center; background: #222; color: #fff; padding: 20px; }
        input[type='text'] { width: 80%; padding: 12px; margin: 10px 0; font-size: 16px; border-radius: 4px; border: none; }
        input[type='submit'] { padding: 12px 24px; font-size: 16px; background: #00e676; border: none; border-radius: 4px; cursor: pointer; font-weight: bold; }
    </style>
</head>
<body>
    <h2>Отправка команды на ИИ</h2>
    <form action='/send' method='GET'>
        <input type='text' name='text' placeholder='Пример: Погода в Москве...' required autofocus><br>
        <input type='submit' value='Отправить на ИИ'>
    </form>
</body>
</html>
)=====";

void updateDisplay(String title, String message, uint16_t color) {
    tft.fillScreen(ST77XX_BLACK);
    tft.setCursor(10, 20);
    tft.setTextColor(ST77XX_WHITE);
    tft.setTextSize(2);
    tft.println(title);
    tft.drawFastHLine(10, 45, 300, 0x7BEF);
    tft.setCursor(10, 70);
    tft.setTextColor(color);
    tft.setTextSize(2);
    tft.println(message);
}

void handleRoot() {
    server.send(200, "text/html", HTML_PAGE);
}

void handleSend() {
    if (server.hasArg("text")) {
        String rawCommand = server.arg("text");
        String utf8Command = urlDecode(rawCommand);

        Serial.println("Отправляем на бэкенд чистый UTF-8: " + utf8Command);
        updateDisplay("AI Router", "Processing...", ST77XX_YELLOW);

        server.sendHeader("Location", "/");
        server.send(303);

        sendToBackend(utf8Command);
    } else {
        server.send(400, "text/plain", "Bad Request");
    }
}

// --- СОХРАНЕНИЕ КАСТОМНЫХ ПАРАМЕТРОВ В NVS ---
void saveParamsCallback() {
    String newToken = String(customToken.getValue());
    String newBackend = String(customBackend.getValue());

    newToken.trim();
    newBackend.trim();

    if (newBackend.length() == 0) {
        newBackend = DEFAULT_BACKEND_URL;
    }

    // Нормализуем адрес: убираем возможный хвост ?text=...
    int idx = newBackend.indexOf("?text=");
    if (idx >= 0) {
        newBackend = newBackend.substring(0, idx);
    }

    prefs.begin("device", false);
    prefs.putString("token", newToken);
    prefs.putString("backend", newBackend);
    prefs.end();

    deviceToken = newToken;
    backendUrl = newBackend;

    Serial.println("Сохранён токен: " + deviceToken);
    Serial.println("Сохранён backend: " + backendUrl);
}

// --- КОЛБЭК РЕЖИМА НАСТРОЙКИ: ВЫВОДИМ ПОДСКАЗКУ НА ЭКРАН ---
void configModeCallback(WiFiManager *myWiFiManager) {
    Serial.println("Режим настройки. AP: " + String(AP_NAME));
    Serial.println("Portal IP: " + WiFi.softAPIP().toString());

    tft.fillScreen(ST77XX_BLACK);
    tft.setCursor(10, 15);
    tft.setTextColor(ST77XX_YELLOW);
    tft.setTextSize(2);
    tft.println("SETUP MODE");
    tft.drawFastHLine(10, 40, 300, 0x7BEF);

    tft.setCursor(10, 60);
    tft.setTextColor(ST77XX_WHITE);
    tft.setTextSize(1);
    tft.println("1. Connect to Wi-Fi:");
    tft.setTextColor(ST77XX_CYAN);
    tft.setTextSize(2);
    tft.println(AP_NAME);
    tft.setTextSize(1);
    tft.setTextColor(ST77XX_WHITE);
    tft.println("2. Open http://192.168.4.1");
    tft.println("3. Enter Wi-Fi, token, backend URL");
}

// --- ПОЛНОЕ СТИРАНИЕ НАСТРОЕК ---
void eraseAllSettings() {
    Serial.println("Стирание всех настроек...");
    wm.resetSettings();

    prefs.begin("device", false);
    prefs.clear();
    prefs.end();

    deviceToken = "";
    backendUrl = DEFAULT_BACKEND_URL;
}

// --- КНОПКА BOOT (GPIO0) ---
// Короткое нажатие (< 3 сек) — голосовая команда.
// Удержание 3+ сек — сброс настроек (как раньше).
void checkResetButton() {
    static bool pressed = false;
    static uint32_t pressStart = 0;

    if (digitalRead(RESET_BUTTON_PIN) == LOW) {
        if (!pressed) {
            pressed = true;
            pressStart = millis();
        } else if (millis() - pressStart >= 3000) {
            updateDisplay("Reset", "Erasing...", ST77XX_RED);
            eraseAllSettings();
            delay(1000);
            ESP.restart();
        }
    } else if (pressed) {
        pressed = false;
        // Отпущена раньше 3 сек — короткое нажатие: запись и отправка голоса
        if (voiceBusy) return; // уже идёт запись/отправка — игнорируем
        if (millis() - pressStart < 3000 && millis() - pressStart > 50) {
            if (recordAudio()) {
                sendVoiceToBackend();
            }
            // Пауза для просмотра результата уже внутри sendVoiceToBackend();
            // если BOOT удерживается (пропуск просмотра), ждём отпускания,
            // чтобы не начать запись заново
            while (digitalRead(RESET_BUTTON_PIN) == LOW) delay(20);
            showIdleScreen();
        }
    }
}

// --- ОПЦИОНАЛЬНАЯ ПРОВЕРКА КНОПКИ ПОСЛЕ СТАРТА ---
// ВНИМАНИЕ: если удерживать GPIO0 при подаче питания, ESP32 уйдёт в режим
// загрузчика, и этот код не выполнится. Для сброса "при включении" лучше
// использовать отдельную кнопку на другом GPIO.
void checkBootReset() {
    pinMode(RESET_BUTTON_PIN, INPUT_PULLUP);
    delay(50);
    if (digitalRead(RESET_BUTTON_PIN) == LOW) {
        Serial.println("Кнопка удерживается после старта...");
        updateDisplay("Reset", "Hold 3 sec...", ST77XX_RED);
        uint32_t start = millis();
        while (digitalRead(RESET_BUTTON_PIN) == LOW) {
            if (millis() - start >= 3000) {
                eraseAllSettings();
                updateDisplay("Reset", "Settings erased", ST77XX_RED);
                delay(1000);
                ESP.restart();
            }
            delay(50);
        }
    }
}

// --- ПРОВЕРКА WI-FI И ПЕРЕПОДКЛЮЧЕНИЕ ---
void ensureWiFiConnected() {
    static bool shown = false;
    static uint32_t lastAttempt = 0;

    if (WiFi.status() == WL_CONNECTED) {
        shown = false;
        return;
    }

    if (!shown) {
        updateDisplay("Wi-Fi", "Reconnecting...", ST77XX_YELLOW);
        shown = true;
    }

    if (millis() - lastAttempt > 10000) {
        lastAttempt = millis();
        Serial.println("Wi-Fi потерян, пробуем переподключиться...");
        WiFi.reconnect();
    }
}

// --- СБОРКА URL БЭКЕНДА ---
String buildBackendUrl(String textCommand) {
    String base = backendUrl;
    base.trim();

    if (base.length() == 0) {
        base = DEFAULT_BACKEND_URL;
    }

    // Убираем возможный хвост ?text=...
    int idx = base.indexOf("?text=");
    if (idx >= 0) {
        base = base.substring(0, idx);
    }

    // Убираем завершающий '/'
    if (base.endsWith("/")) {
        base.remove(base.length() - 1);
    }

    String sep = (base.indexOf('?') >= 0) ? "&" : "?";
    return base + sep + "text=" + urlEncode(textCommand);
}

// --- ЗАПИСЬ АУДИО С MAX4466 ---
// Аналоговая запись ~8 кГц через analogReadMilliVolts (GPIO34 = ADC1,
// работает даже при включённом Wi-Fi, в отличие от ADC2).
// Центральная точка MAX4466 ≈ VCC/2 (~1.65В) => ~1650 мВ.
bool recordAudio() {
    if (voiceBusy) return false;
    // Выделяем буфер только на время записи+отправки
    if (audioBuffer == NULL) {
        audioBuffer = (int16_t*)malloc(RECORD_SAMPLES * sizeof(int16_t));
        if (audioBuffer == NULL) {
            Serial.printf("Ошибка RAM: нет %u байт под аудио! Свободно: %u\n",
                          RECORD_SAMPLES * 2, ESP.getFreeHeap());
            return false;
        }
    }
    voiceBusy = true;

    Serial.println("Запись начата...");
    updateDisplay("Recording", "Speak now!", ST77XX_CYAN);

    const uint32_t samplePeriodUs = 1000000UL / SAMPLE_RATE; // 125 мкс при 8 кГц
    uint32_t nextSampleUs = micros();

    for (int i = 0; i < RECORD_SAMPLES; i++) {
        while ((int32_t)(micros() - nextSampleUs) < 0) { } // ждём момент сэмпла

        uint32_t mv = analogReadMilliVolts(MIC_PIN); // 0..3300 мВ, среднее ~1650
        int32_t centered = (int32_t)mv - 1650;       // убираем DC-смещение
        centered *= 16;                              // масштаб до ~16 бит (1650*16=26400 < 32767)
        if (centered > 32767) centered = 32767;
        if (centered < -32768) centered = -32768;
        audioBuffer[i] = (int16_t)centered;

        nextSampleUs += samplePeriodUs;

        // Опрос кнопки НЕ на первом сэмпле (иначе вложенное "отпускание"
        // перезапустит обработчик), а начиная со второй секунды записи
        if (i >= SAMPLE_RATE && (i % SAMPLE_RATE) == 0) checkResetButton();
    }

    Serial.println("Запись завершена.");
    voiceBusy = false;
    return true;
}
// ПРИМЕЧАНИЕ: аудио-буфер освобождается в checkResetButton() после отправки

// --- СБОРКА WAV-ФАЙЛА В ПАМЯТИ (PCM 16 бит mono 8 кГц, заголовок RIFF 44 байта) ---
size_t buildWav(uint8_t* out, size_t outSize) {
    const size_t dataSize = RECORD_SAMPLES * 2;
    const size_t totalSize = 44 + dataSize;
    if (outSize < totalSize) return 0;

    uint32_t sampleRate = SAMPLE_RATE;
    uint16_t bitsPerSample = 16;
    uint16_t channels = 1;
    uint32_t byteRate = sampleRate * channels * bitsPerSample / 8;
    uint16_t blockAlign = channels * bitsPerSample / 8;
    uint32_t riffSize = 36 + dataSize;
    uint32_t fmtSize = 16;
    uint16_t audioFormat = 1; // PCM
    uint32_t byteCount = dataSize;

    memcpy(out + 0,  "RIFF", 4);
    memcpy(out + 4,  &riffSize, 4);
    memcpy(out + 8,  "WAVE", 4);
    memcpy(out + 12, "fmt ", 4);
    memcpy(out + 16, &fmtSize, 4);
    memcpy(out + 20, &audioFormat, 2);
    memcpy(out + 22, &channels, 2);
    memcpy(out + 24, &sampleRate, 4);
    memcpy(out + 28, &byteRate, 4);
    memcpy(out + 32, &blockAlign, 2);
    memcpy(out + 36, &bitsPerSample, 2);
    memcpy(out + 38, "data", 4);
    memcpy(out + 40, &byteCount, 4);
    memcpy(out + 44, audioBuffer, dataSize);
    return totalSize;
}

// --- ОТПРАВКА ГОЛОСОВОЙ КОМАНДЫ НА БЭКЕНД (POST /voice, multipart/form-data) ---
// Бэк: WAV -> faster-whisper (ru) -> ответ = картинка RGB565 или JSON-команда.
// Отправка стриминговая: тело пишется в сокет частями, без дублирования
// ~160 КБ буферов в RAM (критично рядом с 80 КБ audioBuffer).
void sendVoiceToBackend() {
    if (WiFi.status() != WL_CONNECTED) {
        updateDisplay("Wi-Fi Error", "Disconnected", ST77XX_RED);
        return;
    }
    if (audioBuffer == NULL) {
        Serial.println("Ошибка: аудио-буфер не выделен!");
        updateDisplay("Error", "No audio buf", ST77XX_RED);
        return;
    }

    updateDisplay("Voice", "Sending...", ST77XX_YELLOW);
    Serial.printf("Свободная RAM перед отправкой: %u байт\n", ESP.getFreeHeap());

    // Извлекаем host и порт из backendUrl
    String host = backendUrl;
    int idx = host.indexOf("://");
    if (idx >= 0) host = host.substring(idx + 3);
    idx = host.indexOf('/');
    if (idx >= 0) host = host.substring(0, idx);

    String hostName = host;
    int port = 80;
    idx = host.indexOf(':');
    if (idx >= 0) {
        hostName = host.substring(0, idx);
        port = host.substring(idx + 1).toInt();
        if (port <= 0) port = 80;
    }

    WiFiClient client;
    Serial.printf("Подключение к %s:%d ...\n", hostName.c_str(), port);
    if (!client.connect(hostName.c_str(), port, 10000)) {
        Serial.println("Ошибка: не удалось подключиться к бэкенду!");
        updateDisplay("Error", "Connect fail", ST77XX_RED);
        return;
    }

    // Части multipart-тела (маленькие, в строках)
    String boundary = "----ESP32VoiceBoundary7d1a2c";
    String head = "--" + boundary + "\r\n";
    head += "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n";
    head += "Content-Type: audio/wav\r\n\r\n";
    String tail = "\r\n--" + boundary + "--\r\n";

    // WAV-заголовок 44 байта в локальном массиве
    const size_t dataSize = RECORD_SAMPLES * 2;
    uint8_t wavHeader[44];
    uint32_t sampleRate = SAMPLE_RATE;
    uint16_t bitsPerSample = 16;
    uint16_t channels = 1;
    uint32_t byteRate = sampleRate * channels * bitsPerSample / 8;
    uint16_t blockAlign = channels * bitsPerSample / 8;
    uint32_t riffSize = 36 + dataSize;
    uint32_t fmtSize = 16;
    uint16_t audioFormat = 1; // PCM
    uint32_t byteCount = (uint32_t)dataSize;
    memcpy(wavHeader + 0,  "RIFF", 4);
    memcpy(wavHeader + 4,  &riffSize, 4);
    memcpy(wavHeader + 8,  "WAVE", 4);
    memcpy(wavHeader + 12, "fmt ", 4);
    memcpy(wavHeader + 16, &fmtSize, 4);
    memcpy(wavHeader + 20, &audioFormat, 2);
    memcpy(wavHeader + 22, &channels, 2);
    memcpy(wavHeader + 24, &sampleRate, 4);
    memcpy(wavHeader + 28, &byteRate, 4);
    memcpy(wavHeader + 32, &blockAlign, 2);
    memcpy(wavHeader + 36, &bitsPerSample, 2);
    memcpy(wavHeader + 38, "data", 4);
    memcpy(wavHeader + 40, &byteCount, 4);

    const size_t contentLength = head.length() + 44 + dataSize + tail.length();

    String req = "POST /voice HTTP/1.1\r\n";
    req += "Host: " + host + "\r\n";
    req += "Content-Type: multipart/form-data; boundary=" + boundary + "\r\n";
    req += "Content-Length: " + String(contentLength) + "\r\n";
    if (deviceToken.length() > 0) {
        req += "Authorization: Bearer " + deviceToken + "\r\n";
    }
    req += "Connection: close\r\n\r\n";

    Serial.println("POST /voice, тело " + String(contentLength) + " байт. Отправка...");

    // Отправляем частями, данные аудио идут прямо из буфера записи
    client.print(req);
    client.print(head);
    client.write(wavHeader, 44);
    client.write((uint8_t*)audioBuffer, dataSize);
    client.print(tail);

    // Данные отправлены — немедленно освобождаем 80 КБ буфера: они нужны
    // под буфер картинки 108 КБ при чтении ответа сервера.
    free(audioBuffer);
    audioBuffer = NULL;
    Serial.printf("Аудио отправлено, буфер освобождён. Свободно RAM: %u\n", ESP.getFreeHeap());

    // Ждём ответ сервера (STT + ИИ могут обрабатываться до 30 сек)
    uint32_t waitStart = millis();
    while (client.available() == 0) {
        if (!client.connected() || millis() - waitStart > 35000) {
            Serial.println("Ошибка: сервер не ответил (таймаут).");
            updateDisplay("Error", "Server timeout", ST77XX_RED);
            client.stop();
            delay(2000);
            return;
        }
        delay(50);
    }

    // Читаем статусную строку и заголовки ответа
    client.setTimeout(10000); // таймаут на ожидание данных при чтении строк
    String statusLine = client.readStringUntil('\n');
    Serial.println("Статус: " + statusLine);
    int httpCode = 0;
    if (statusLine.startsWith("HTTP/1.")) {
        int sp1 = statusLine.indexOf(' ');
        httpCode = statusLine.substring(sp1 + 1, sp1 + 4).toInt();
    }

    String contentType = "";
    // Читаем заголовки: каждая строка уже доступна после проверки available(),
    // иначе readStringUntil зависает на таймауте
    uint32_t headerTimeout = millis();
    bool headersDone = false;
    while (!headersDone && millis() - headerTimeout < 20000) {
        if (client.available() > 0) {
            String line = client.readStringUntil('\n');
            if (line.length() <= 1) {
                headersDone = true; // пустая строка = конец заголовков
            } else {
                String lower = line; lower.toLowerCase();
                if (lower.startsWith("content-type:")) {
                    contentType = line.substring(13);
                    contentType.trim();
                }
            }
        } else {
            delay(10);
            if (!client.connected()) break; // сервер закрыл соединение
        }
    }

    if (httpCode != 200) {
        Serial.printf("Ошибка HTTP голосовой команды, код: %d\n", httpCode);
        updateDisplay("Voice Error", "Code: " + String(httpCode), ST77XX_RED);
        client.stop();
        delay(2000);
        return;
    }

    Serial.println("Content-Type ответа: " + contentType);

    if (contentType.indexOf("application/octet-stream") >= 0 || contentType.length() == 0) {
        // Бинарная картинка RGB565 — читаем поток в буфер дисплея
        size_t bufferSize = 108800; // 320 * 170 * 2
        uint8_t* imgBuf = (uint8_t*)malloc(bufferSize);
        if (imgBuf == NULL) {
            Serial.println("Ошибка RAM: не хватило памяти под картинку!");
            updateDisplay("Error", "Out of RAM", ST77XX_RED);
            client.stop();
            return;
        }
        size_t bytesRead = 0;
        uint32_t lastReadTime = millis();
        uint32_t globalTimeout = millis();
        while (bytesRead < bufferSize && (millis() - globalTimeout < 10000)) {
            int available = client.available();
            if (available > 0) {
                size_t toRead = min((size_t)available, bufferSize - bytesRead);
                bytesRead += client.readBytes(&imgBuf[bytesRead], toRead);
                lastReadTime = millis();
            } else {
                delay(5);
                if (millis() - lastReadTime > 2000) break;
            }
        }
        Serial.printf("Прочитано %d из %d байт картинки\n", bytesRead, bufferSize);
        if (bytesRead == bufferSize) {
            tft.drawRGBBitmap(0, 0, (uint16_t*)imgBuf, 320, 170);
            // Результат остаётся на экране, пока не нажата BOOT.
            // Переход в режим ожидания выполнит checkResetButton() после отпускания.
            Serial.println("Результат на экране. Нажмите BOOT для возврата...");
            while (digitalRead(RESET_BUTTON_PIN) == HIGH) delay(50);
        } else {
            updateDisplay("Error", "Stream Corrupted", ST77XX_RED);
            delay(2000);
        }
        free(imgBuf);
    } else {
        // JSON (например, команды countdown, clock)
        String payload = client.readString();
        StaticJsonDocument<500> doc;
        if (deserializeJson(doc, payload) == DeserializationError::Ok) {
            String type = doc["type"].as<String>();
            if (type == "action" && doc["command"].as<String>() == "countdown") {
                runLocalCountdown(doc["duration_seconds"].as<int>());
            } else if (type == "action" && doc["command"].as<String>() == "clock") {
                runLocalClock(doc["epoch_utc"].as<long>(), doc["offset_seconds"].as<long>());
            }
        } else {
            Serial.println("Ошибка парсинга JSON-ответа: " + payload.substring(0, 200));
        }
    }

    client.stop();
    Serial.printf("Свободная RAM после отправки: %u байт\n", ESP.getFreeHeap());
}

// --- ОТПРАВКА ТЕКСТОВОЙ КОМАНДЫ НА БЭКЕНД ---
void sendToBackend(String textCommand) {
    if (WiFi.status() != WL_CONNECTED) {
        updateDisplay("Wi-Fi Error", "Disconnected", ST77XX_RED);
        return;
    }

    HTTPClient http;

    String fullUrl = buildBackendUrl(textCommand);

    // Закомментированный вариант передачи токена через GET-параметр:
    // String fullUrl = buildBackendUrl(textCommand) + "&token=" + urlEncode(deviceToken);

    Serial.println("Запрос к бэкенду: " + fullUrl);

    http.begin(fullUrl);
    http.setTimeout(15000);

    // Передаём токен устройства в заголовке Authorization
    if (deviceToken.length() > 0) {
        http.addHeader("Authorization", String("Bearer ") + deviceToken);
        // Альтернативный заголовок, если удобнее на FastAPI:
        // http.addHeader("X-Device-Token", deviceToken);
    } else {
        Serial.println("Внимание: токен устройства не задан!");
    }

    const char* headerNames[] = {"Content-Type"};
    http.collectHeaders(headerNames, 1);

    int httpCode = http.GET();

    if (httpCode == HTTP_CODE_OK) {
        String contentType = http.header("Content-Type");
        Serial.println("Content-Type ответа: " + contentType);

        // --- ВАРИАНТ 1: БИНАРНАЯ КАРТИНКА ---
        if (contentType.indexOf("application/octet-stream") >= 0 || contentType.length() == 0) {
            Serial.println("Получен бинарник картинки. Начинаем защищённое чтение...");

            size_t bufferSize = 108800; // 320 * 170 * 2 байта
            uint8_t* dynamicBuffer = (uint8_t*)malloc(bufferSize);

            if (dynamicBuffer == NULL) {
                Serial.println("Ошибка RAM: не удалось выделить память под картинку!");
                updateDisplay("Error", "Out of RAM", ST77XX_RED);
                http.end();
                return;
            }

            WiFiClient* stream = http.getStreamPtr();
            size_t bytesRead = 0;

            uint32_t lastReadTime = millis();
            uint32_t globalTimeout = millis();

            while (bytesRead < bufferSize && (millis() - globalTimeout < 10000)) {
                int available = stream->available();

                if (available > 0) {
                    size_t toRead = min((size_t)available, bufferSize - bytesRead);
                    size_t readNow = stream->readBytes(&dynamicBuffer[bytesRead], toRead);
                    bytesRead += readNow;
                    lastReadTime = millis();
                } else {
                    delay(5);
                    if (millis() - lastReadTime > 2000) {
                        Serial.println("Таймаут ожидания пакета данных (2 сек)...");
                        break;
                    }
                }
            }

            Serial.printf("Результат получения данных: прочитано %d из %d байт.\n", bytesRead, bufferSize);

            if (bytesRead == bufferSize) {
                Serial.println("Поток чистый! Отрисовываем картинку на IPS дисплей...");
                tft.drawRGBBitmap(0, 0, (uint16_t*)dynamicBuffer, 320, 170);
            } else {
                Serial.printf("Ошибка: Недогруз! Не хватило %d байт.\n", (bufferSize - bytesRead));
                updateDisplay("Error", "Stream Corrupted", ST77XX_RED);
            }

            free(dynamicBuffer);
            Serial.println("Буфер RAM успешно очищен.");
        }
        // --- ВАРИАНТ 2: JSON-КОМАНДА ---
        else {
            String payload = http.getString();

            StaticJsonDocument<500> doc;
            DeserializationError error = deserializeJson(doc, payload);

            if (error) {
                Serial.print("Ошибка парсинга JSON: ");
                Serial.println(error.c_str());
                updateDisplay("Error", "JSON Failed", ST77XX_RED);
                http.end();
                return;
            }

            String type = doc["type"].as<String>();
            if (type == "action") {
                String command = doc["command"].as<String>();
                if (command == "countdown") {
                    int seconds = doc["duration_seconds"].as<int>();
                    runLocalCountdown(seconds);
                } else if (command == "clock") {
                    runLocalClock(doc["epoch_utc"].as<long>(), doc["offset_seconds"].as<long>());
                }
            }
        }
    } else {
        Serial.printf("Ошибка HTTP запроса, код: %d\n", httpCode);
        updateDisplay("HTTP Error", "Code: " + String(httpCode), ST77XX_RED);
    }

    http.end();
}

// --- ЛОКАЛЬНЫЙ ТАЙМЕР ОБРАТНОГО ОТСЧЁТА ---
void runLocalCountdown(int totalSeconds) {
    for (int i = totalSeconds; i >= 0; i--) {
        tft.fillScreen(ST77XX_BLACK);
        tft.drawRect(5, 5, 310, 160, ST77XX_RED);

        tft.setCursor(95, 20);
        tft.setTextColor(ST77XX_WHITE);
        tft.setTextSize(2);
        tft.print("COUNTDOWN");

        int mins = i / 60;
        int secs = i % 60;

        tft.setTextSize(6);
        tft.setCursor(90, 55);
        tft.setTextColor(ST77XX_GREEN);

        if (mins < 10) tft.print("0");
        tft.print(mins);
        tft.print(":");
        if (secs < 10) tft.print("0");
        tft.print(secs);

        int barWidth = map(i, 0, totalSeconds, 0, 290);
        tft.fillRect(15, 135, barWidth, 15, ST77XX_RED);
        tft.drawRect(13, 133, 294, 19, ST77XX_WHITE);

        server.handleClient();
        checkResetButton();
        delay(1000);
    }

    tft.fillScreen(ST77XX_BLACK);
    tft.setCursor(110, 70);
    tft.setTextColor(ST77XX_YELLOW);
    tft.setTextSize(4);
    tft.println("DONE!");
    delay(5000);
    showIdleScreen(); // возвращаемся в режим ожидания
}

// --- ЛОКАЛЬНЫЕ ЧАСЫ (команда "clock" от бэкенда) ---
// Бэк передаёт текущее Unix-время (UTC) и смещение часового пояса.
// Устройство само тикает время по millis() до выхода по кнопке BOOT.
void runLocalClock(long epochUtc, long offsetSeconds) {
    long base = epochUtc + offsetSeconds; // локальное время в секундах
    long startMillis = millis();

    tft.fillScreen(ST77XX_BLACK);
    tft.drawRect(5, 5, 310, 160, ST77XX_CYAN);
    tft.setCursor(80, 20);
    tft.setTextColor(ST77XX_WHITE);
    tft.setTextSize(2);
    tft.print("CLOCK");

    long lastShownSec = -1;
    Serial.println("Часы запущены. Нажмите BOOT для выхода...");

    // Работаем, пока пользователь не нажмёт BOOT
    while (digitalRead(RESET_BUTTON_PIN) == HIGH) {
        long elapsed = (long)(millis() - startMillis) / 1000;
        long totalSec = base + elapsed;

        // Разрыв только при смене отображаемой секунды
        if (totalSec != lastShownSec) {
            lastShownSec = totalSec;

            long daySec = totalSec % 86400;
            int hh = (int)(daySec / 3600);
            int mm = (int)((daySec % 3600) / 60);
            int ss = (int)(daySec % 60);

            // "HH:MM:SS" = 8 символов, при size 6 это 288 px по ширине.
            // Центрируем: x = (320 - 288) / 2 = 16. Одна строка на весь экран.
            tft.fillRect(0, 60, 320, 70, ST77XX_BLACK);

            tft.setTextSize(6);
            tft.setCursor(16, 70);
            tft.setTextColor(ST77XX_GREEN);
            if (hh < 10) tft.print("0");
            tft.print(hh);
            tft.print(":");
            if (mm < 10) tft.print("0");
            tft.print(mm);
            tft.print(":");
            if (ss < 10) tft.print("0");
            tft.print(ss);
        }
        delay(100);
    }

    // Ждём отпускания кнопки, чтобы не стартовать запись голосом
    while (digitalRead(RESET_BUTTON_PIN) == LOW) delay(20);
    showIdleScreen();
}

String urlDecode(String str) {
    String decoded = "";
    char ch;
    int i, j;
    for (i = 0; i < str.length(); i++) {
        if (str[i] == '%') {
            sscanf(str.substring(i + 1, i + 3).c_str(), "%x", &j);
            ch = static_cast<char>(j);
            decoded += ch;
            i += 2;
        } else if (str[i] == '+') {
            decoded += ' ';
        } else {
            decoded += str[i];
        }
    }
    return decoded;
}

String urlEncode(String str) {
    String encodedString = "";
    char c;
    char code0;
    char code1;
    for (int i = 0; i < str.length(); i++) {
        c = str.charAt(i);
        if (isalnum(c)) {
            encodedString += c;
        } else if (c == ' ') {
            encodedString += "%20";
        } else {
            code1 = (c & 0xf) + ((c & 0xf) > 9 ? 'A' - 10 : '0');
            c = (c >> 4) & 0xf;
            code0 = c + (c > 9 ? 'A' - 10 : '0');
            encodedString += '%';
            encodedString += code0;
            encodedString += code1;
        }
    }
    return encodedString;
}

// --- SETUP ---
void setup() {
    Serial.begin(115200);
    delay(100);

    // Инициализация дисплея
    tft.init(170, 320);
    tft.setRotation(1);
    updateDisplay("System", "Starting...", ST77XX_WHITE);

    pinMode(RESET_BUTTON_PIN, INPUT_PULLUP);

    // Читаем сохранённые параметры из NVS
    prefs.begin("device", true);
    deviceToken = prefs.getString("token", "");
    backendUrl = prefs.getString("backend", DEFAULT_BACKEND_URL);
    prefs.end();

    // Подставляем сохранённые значения в поля портала
    customToken.setValue(deviceToken.c_str(), 64);
    customBackend.setValue(backendUrl.c_str(), 128);

    // Опциональная проверка кнопки после старта (см. предупреждение выше)
    checkBootReset();

    // Настройка WiFiManager
    wm.setDebugOutput(true);
    wm.setAPCallback(configModeCallback);
    wm.setSaveParamsCallback(saveParamsCallback);
    wm.setConfigPortalTimeout(300); // 5 минут на настройку, потом перезагрузка

    wm.addParameter(&customToken);
    wm.addParameter(&customBackend);

    updateDisplay("Wi-Fi", "Connecting...", ST77XX_YELLOW);

    bool connected = wm.autoConnect(AP_NAME, AP_PASSWORD);

    if (!connected) {
        Serial.println("Не удалось подключиться, портал закрыт по таймауту. Перезагрузка...");
        updateDisplay("Wi-Fi", "Setup timeout\nRebooting...", ST77XX_RED);
        delay(2000);
        ESP.restart();
    }

    Serial.println("Wi-Fi подключен: " + WiFi.localIP().toString());

    // Выводим IP на экран
    tft.fillScreen(ST77XX_BLACK);
    tft.setCursor(10, 15);
    tft.setTextColor(ST77XX_GREEN);
    tft.setTextSize(2);
    tft.println("Wi-Fi OK");
    tft.drawFastHLine(10, 40, 300, 0x7BEF);

    tft.setCursor(10, 60);
    tft.setTextColor(ST77XX_CYAN);
    tft.setTextSize(1);
    tft.println("Open in browser:");
    tft.setTextSize(2);
    tft.println("http://" + WiFi.localIP().toString());

    tft.setTextSize(1);
    tft.setTextColor(ST77XX_WHITE);
    tft.println("Token: " + String(deviceToken.length() ? "set" : "NOT SET!"));

    // Инициализация аудио: ADC-аттенюация 11 дБ.
    // Аудио-буфер выделяется только на время записи (см. recordAudio),
    // чтобы 80 КБ не занимали RAM постоянно — иначе не хватает памяти
    // под буфер картинки 108 КБ при получении ответа бэкенда.
    analogSetPinAttenuation(MIC_PIN, ADC_11db);

    server.on("/", handleRoot);
    server.on("/send", handleSend);
    server.begin();
    Serial.println("Web-сервер запущен");

    showIdleScreen();
}

// --- ЭКРАН ОЖИДАНИЯ ---
void showIdleScreen() {
    tft.fillScreen(ST77XX_BLACK);
    tft.setCursor(10, 15);
    tft.setTextColor(ST77XX_GREEN);
    tft.setTextSize(2);
    tft.println("Ready");
    tft.drawFastHLine(10, 40, 300, 0x7BEF);

    tft.setCursor(10, 60);
    tft.setTextColor(ST77XX_CYAN);
    tft.setTextSize(1);
    tft.println("Web: http://" + WiFi.localIP().toString());
    tft.setTextColor(ST77XX_YELLOW);
    tft.setTextSize(2);
    tft.println("BOOT = Voice");
    tft.setTextSize(1);
    tft.setTextColor(ST77XX_WHITE);
    tft.println("Press BOOT: record 5s & send");
    tft.println("Hold BOOT 3s: reset settings");
}

// --- LOOP ---
void loop() {
    checkResetButton();
    ensureWiFiConnected();
    server.handleClient();
    delay(2);
}