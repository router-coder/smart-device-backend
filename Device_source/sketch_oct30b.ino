#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
// #include <Base64.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <SPI.h>

// --- НАСТРОЙКИ WI-FI ---
const char* ssid = "***";
const char* password = "***";

// --- НАСТРОЙКА БЭКЕНДА ---
// Замените на IP-адрес вашего компьютера или сервера, где запущен FastAPI
// Порт по умолчанию 8000, эндпоинт /command
const String backend_url = "http://188.120.254.139:8000/command?text="; 



WebServer server(80);

// --- ПИНЫ ДИСПЛЕЯ ---
#define TFT_CS 15
#define TFT_RST 4
#define TFT_DC 2
Adafruit_ST7789 tft = Adafruit_ST7789(TFT_CS, TFT_DC, TFT_RST);

// Буфер для декодирования картинки. Разрешение 320x170 пикселей (альбомная ориентация),
// по 2 байта на пиксель (RGB565). Общий размер: 108 800 байт.

// Шаблон HTML страницы для смартфона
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

// Прототипы функций, объявленных ниже
String urlDecode(String str);
void sendToBackend(String textCommand);
void runLocalCountdown(int totalSeconds);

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
        
        // Декодируем из браузерного URL формата (%D0...) в нормальный UTF-8 русский текст
        String utf8Command = urlDecode(rawCommand); 
        Serial.println("Отправляем на бэкенд чистый UTF-8: " + utf8Command);
        
        // Показываем статус на экране перед запросом к ИИ
        updateDisplay("AI Router", "Processing...", ST77XX_YELLOW);
        
        // Отправляем пользователя обратно на форму ввода
        server.sendHeader("Location", "/");
        server.send(303); 
        
        // ВАЖНО: Передаем именно раскодированную строку utf8Command, а не rawCommand!
        sendToBackend(utf8Command);
    } else {
        server.send(400, "text/plain", "Bad Request");
    }
}

// Функция отправки команды на FastAPI бэкенд и обработки JSON-ответа
void sendToBackend(String textCommand) {
    if (WiFi.status() == WL_CONNECTED) {
        HTTPClient http;
        
        String safeCommand = urlEncode(textCommand);
        String fullUrl = backend_url + safeCommand;
        Serial.println("Запрос к бэкенду: " + fullUrl);
        
        http.begin(fullUrl);

        const char* headerNames[] = {"Content-Type"};
        http.collectHeaders(headerNames, 1); // Заставляем ESP32 прочитать заголовок типа данных

        int httpCode = http.GET();
        
        if (httpCode == HTTP_CODE_OK) {
            // Проверяем тип контента, который прислал сервер
            String contentType = http.header("Content-Type");
            Serial.println("Content-Type ответа: " + contentType);
            
            // --- ВАРИАНТ 1: СЕРВЕР ПРИСЛАЛ КАРТИНКУ (Бинарный поток) ---
            // Если в заголовке бинарник ИЛИ заголовок пустой (но код ответа 200)
            if (contentType.indexOf("application/octet-stream") >= 0 || contentType.length() == 0) {
                Serial.println("Получен бинарник картинки. Начинаем защищенное чтение...");
                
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
                
                // Читаем порциями, пока не соберем все 108800 байт
                // Даем 10 секунд на полную загрузку и 2 секунды таймаута на ожидание конкретного чанка
                while (bytesRead < bufferSize && (millis() - globalTimeout < 10000)) {
                    int available = stream->available();
                    
                    if (available > 0) {
                        size_t toRead = min((size_t)available, bufferSize - bytesRead);
                        size_t readNow = stream->readBytes(&dynamicBuffer[bytesRead], toRead);
                        bytesRead += readNow;
                        lastReadTime = millis(); // Сбрасываем таймаут удержания чанка
                    } else {
                        // Если в буфере пусто, ждем чуть-чуть прибытия новых пакетов из сети
                        delay(5); 
                        if (millis() - lastReadTime > 2000) {
                            Serial.println("Таймаут ожидания пакета данных (2 сек)...");
                            break; // Сеть зависла, выходим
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
                
                free(dynamicBuffer); // Освобождаем память
                Serial.println("Буфер RAM успешно очищен.");
            } 
            // --- ВАРИАНТ 2: СЕРВЕР ПРИСЛАЛ КОМАНДУ (JSON) ---
            else {
                String payload = http.getString();
                
                // Буфер теперь микроскопический, всего 500 байт! Ошибок парсинга не будет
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
                    }
                }
            }
        } else {
            Serial.printf("Ошибка HTTP запроса, код: %d\n", httpCode);
            updateDisplay("HTTP Error", "Code: " + String(httpCode), ST77XX_RED);
        }
        http.end();
    } else {
        updateDisplay("Wi-Fi Error", "Disconnected", ST77XX_RED);
    }
}

// Подпрограмма локального таймера обратного отсчета на экране ESP32
void runLocalCountdown(int totalSeconds) {
    // Экран уже в альбомном режиме (setRotation(1)), ширина 320, высота 170
    
    for (int i = totalSeconds; i >= 0; i--) {
        tft.fillScreen(ST77XX_BLACK);
        
        // Красивая рамка таймера (альбомная ориентация)
        tft.drawRect(5, 5, 310, 160, ST77XX_RED);
        
        tft.setCursor(95, 20);
        tft.setTextColor(ST77XX_WHITE);
        tft.setTextSize(2);
        tft.print("COUNTDOWN");
        
        // Считаем минуты и секунды
        int mins = i / 60;
        int secs = i % 60;
        
        // Вывод времени огромным шрифтом по центру
        tft.setTextSize(6);
        tft.setCursor(90, 55);
        tft.setTextColor(ST77XX_GREEN);
        
        if (mins < 10) tft.print("0");
        tft.print(mins);
        tft.print(":");
        if (secs < 10) tft.print("0");
        tft.print(secs);
        
        // Полоса прогресса внизу экрана
        int barWidth = map(i, 0, totalSeconds, 0, 290);
        tft.fillRect(15, 135, barWidth, 15, ST77XX_RED);
        tft.drawRect(13, 133, 294, 19, ST77XX_WHITE);
        
        // Если кто-то прислал новую команду на веб-сервер во время таймера, 
        // даем серверу обработать запрос и прервать таймер при необходимости
        server.handleClient();
        
        delay(1000); 
    }
    
    // По окончании таймера
    tft.fillScreen(ST77XX_BLACK);
    tft.setCursor(110, 70);
    tft.setTextColor(ST77XX_YELLOW);
    tft.setTextSize(4);
    tft.println("DONE!");
    delay(3000);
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

// Собственная функция декодирования Base64 для независимости от библиотек
size_t decodeBase64Custom(const String& input, uint8_t* output) {
    const char lookup[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t inputLen = input.length();
    if (inputLen == 0) return 0;

    // Считаем паддинг (=) в конце строки
    int padding = 0;
    if (inputLen > 1 && input[inputLen - 1] == '=') padding++;
    if (inputLen > 2 && input[inputLen - 2] == '=') padding++;

    size_t outLen = (inputLen * 3) / 4 - padding;
    size_t i = 0, j = 0;
    uint32_t accum = 0;
    int bits = 0;

    for (i = 0; i < inputLen; i++) {
        char c = input[i];
        if (c == '=') break;
        
        // Ищем индекс символа в таблице lookup
        const char* p = strchr(lookup, c);
        if (!p) continue; // Пропускаем невалидные символы (пробелы, переносы)
        
        accum = (accum << 6) | (p - lookup);
        bits += 6;
        
        if (bits >= 8) {
            bits -= 8;
            output[j++] = (accum >> bits) & 0xFF;
        }
    }
    return j; // Возвращаем реальное количество декодированных байт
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

void setup() {
    Serial.begin(115200);
    
    // Инициализация дисплея. Альбомное разрешение 320x170.
    tft.init(170, 320);
    tft.setRotation(1); // Альбомный режим для картинок бэкенда
    
    updateDisplay("System", "Connecting to Wi-Fi...", ST77XX_YELLOW);
    
    WiFi.begin(ssid, password);
    while (WiFi.status() != WL_CONNECTED) {
        delay(500);
        Serial.print(".");
    }
    
    Serial.println("\nWi-Fi подключен!");
    updateDisplay("Connected!", "Go to URL:\nhttp://" + WiFi.localIP().toString(), ST77XX_CYAN);
    
    server.on("/", handleRoot);
    server.on("/send", handleSend);
    server.begin();
    Serial.println("Web-сервер запущен");
}

void loop() {
    server.handleClient();
    delay(2); 
}
