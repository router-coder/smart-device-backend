import os
import io
import time
import base64
import random
from datetime import datetime, timedelta
import requests
from urllib.parse import quote
from dotenv import load_dotenv
from fastapi import FastAPI, Query, Response, UploadFile, File
from fastapi.responses import JSONResponse
from fastapi.responses import StreamingResponse
from PIL import Image, ImageDraw, ImageFont
from pydantic import BaseModel

load_dotenv()

app = FastAPI()

import time as _time

# HTTP-сессия с переиспользованием TLS-соединений (экономит время handshake)
http_session = requests.Session()

# Кэши ответов внешних API — снижают время ответа бэкенда, чтобы уложиться в таймаут устройства
_geo_cache = {}      # {город: (lat, lon, name, timestamp)}
_weather_cache = {}  # {(lat, lon): (данные, timestamp)}
_currency_cache = {} # {(base, symbols_tuple): (rates, timestamp)}
GEO_CACHE_TTL = 86400      # координаты города — сутки
WEATHER_CACHE_TTL = 300    # погода — 5 минут
CURRENCY_CACHE_TTL = 3600  # курсы — час (API обновляет раз в сутки)

# Константы настроек
LLM_API_URL = os.getenv("LLM_API_URL", "https://caila.io/api/providers/openrouter/v1/").rstrip('/')
LLM_MODEL = os.getenv("LLM_MODEL", "z-ai/glm-5.3-flash")
LLM_TOKEN = os.getenv("LLM_TOKEN", "")

# Разрешение экрана ESP32 (горизонтальная / альбомная ориентация)
WIDTH = 320
HEIGHT = 170

# --------------------------------------------------------------------------
# SPEECH-TO-TEXT: Яндекс SpeechKit, синхронное распознавание (ru-RU).
# Платформа принимает сырой LPCM (без WAV-заголовка) или OGG/MP3.
# Наша запись с ESP32 — WAV (PCM 16 бит mono 8 кГц), поэтому отрезаем
# 44-байтовый RIFF-заголовок и отправляем чистый PCM.
# В .env: AI_STUDIO_TOKEN (API-ключ), опционально YC_FOLDER_ID.
# --------------------------------------------------------------------------

SPEECHKIT_URL = "https://stt.api.cloud.yandex.net/speech/v1/stt:recognize"
YC_FOLDER_ID = os.getenv("YC_FOLDER_ID", "")


def transcribe_wav(wav_bytes: bytes) -> str:
    """Распознаёт русский язык через Яндекс SpeechKit. Возвращает текст или пустую строку."""
    try:
        api_key = os.getenv("AI_STUDIO_TOKEN", "")
        if not api_key:
            print("Ошибка: AI_STUDIO_TOKEN не задан в .env!")
            return ""

        # Отрезаем WAV-заголовок (44 байта), SpeechKit принимает сырой LPCM
        pcm = wav_bytes[44:] if len(wav_bytes) > 44 else wav_bytes

        params = {
            "lang": "ru-RU",
            "topic": "general",
            "format": "lpcm",
            "sampleRateHertz": "8000",
        }
        if YC_FOLDER_ID:
            params["folderId"] = YC_FOLDER_ID

        headers = {
            "Authorization": f"Api-Key {api_key}",
            "Content-Type": "application/octet-stream",
        }

        res = http_session.post(SPEECHKIT_URL, params=params, headers=headers,
                                data=pcm, timeout=25)
        res.raise_for_status()
        data = res.json()

        if data.get("result"):
            result = data["result"]
            # result обычно строка; на всякий случай поддерживаем и список чанков
            text = " ".join(result) if isinstance(result, list) else str(result)
            text = text.strip()
            print(f"STT (Yandex): '{text}'")
            return text
        print("STT: пустой результат, ответ сервера: " + str(data)[:200])
        return ""
    except Exception as e:
        import traceback
        traceback.print_exc()
        body = getattr(getattr(e, 'response', None), 'text', '')
        if body:
            print("STT ошибка, ответ Yandex: " + body[:300])
        return ""

# Вспомогательная функция: Конвертация PIL Image в массив байт RGB565.
# ВАЖНО: байты идут в порядке Little Endian (младший байт первым) — так их ожидает
# drawRGBBitmap на ESP32: он собирает uint16 в little-endian, а в SPI отправляет старший байт.
def image_to_rgb565_bytes(img: Image.Image) -> bytes:
    img = img.resize((WIDTH, HEIGHT)).convert('RGB')
    pixels = img.load()
    out_bytes = bytearray()
    for y in range(HEIGHT):
        for x in range(WIDTH):
            r, g, b = pixels[x, y]
            rgb565 = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
            out_bytes.append(rgb565 & 0xFF)        # младший байт первым
            out_bytes.append((rgb565 >> 8) & 0xFF) # старший байт вторым
    return bytes(out_bytes)

# Вспомогательная функция: Чёткий текст без антиалиасинга.
# На экране 320x170 сглаженные шрифты выглядят размытыми "мылом", поэтому
# текст рисуется через 1-битную маску с порогом — только чистые пиксели цвета.
def draw_text_sharp(img: Image.Image, xy, text, fill, font):
    mask = Image.new("L", img.size, 0)
    md = ImageDraw.Draw(mask)
    md.text(xy, text, fill=255, font=font)
    mask = mask.point(lambda p: 255 if p > 140 else 0)  # жёсткий порог без полутонов
    solid = Image.new("RGB", img.size, fill)
    img.paste(solid, (0, 0), mask)

# Вспомогательная функция: Отрисовка базового экрана с рамкой и временем
def create_base_image(bg_color=(0, 20, 40)):
    img = Image.new('RGB', (WIDTH, HEIGHT), color=bg_color)
    draw = ImageDraw.Draw(img)
    # Рамка
    draw.rectangle([(0, 0), (WIDTH - 1, HEIGHT - 1)], outline=(0, 255, 255))
    return img, draw

def get_default_font(size=14):
    try:
        # Путь для Linux (сервер). Если у вас Windows, замените на "arial.ttf"
        return ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", size)
    except IOError:
        return ImageFont.load_default()

# Вспомогательная функция: Упаковка картинки в RGB565 и отдача целиком (с Content-Length).
# Важно: StreamingResponse без Content-Length заставляет устройство ждать "ещё чанки"
# до таймаута (-11), а недогруженный поток рисуется битым экраном.
def stream_image(img: Image.Image) -> Response:
    return Response(content=image_to_rgb565_bytes(img), media_type="application/octet-stream")

# --------------------------------------------------------------------------
# ИНСТРУМЕНТ 1: ПОГОДА (Запрос к бесплатному геокодеру и Open-Meteo)
# --------------------------------------------------------------------------
def _geocode(city: str):
    """Геокодинг с кэшем. Возвращает (lat, lon, name) или None."""
    key = city.lower().strip()
    hit = _geo_cache.get(key)
    if hit and (_time.time() - hit[3]) < GEO_CACHE_TTL:
        return hit[0], hit[1], hit[2]
    try:
        geo_url = f"https://geocoding-api.open-meteo.com/v1/search?name={quote(city)}&count=1&language=ru"
        geo_res = http_session.get(geo_url, timeout=2.5).json()
        if not geo_res.get("results"):
            return None
        location = geo_res["results"][0]
        data = (location["latitude"], location["longitude"], location.get("name", city))
        _geo_cache[key] = data + (_time.time(),)
        return data
    except Exception:
        return None

def fetch_weather(city: str) -> str:
    try:
        # 1. Получаем координаты города (с кэшем)
        geo = _geocode(city)
        if geo is None:
            return f"Город {city} не найден."
        lat, lon, name_ru = geo

        # 2. Получаем погоду (с кэшем)
        cache_key = (round(lat, 2), round(lon, 2))
        hit = _weather_cache.get(cache_key)
        if not (hit and (_time.time() - hit[1]) < WEATHER_CACHE_TTL):
            weather_url = f"https://api.open-meteo.com/v1/forecast?latitude={lat}&longitude={lon}&current_weather=true"
            w_res = http_session.get(weather_url, timeout=2.5).json()
            curr = w_res["current_weather"]
            hit = (f"Погода в {name_ru}:\n{curr['temperature']}°C\nВетер: {curr['windspeed']}м/с", _time.time())
            _weather_cache[cache_key] = hit

        return hit[0]
    except Exception as e:
        return f"Ошибка погоды: {str(e)}"

# --------------------------------------------------------------------------
# ИНСТРУМЕНТ 2: ПРОГНОЗ НА 3 ДНЯ (Open-Meteo daily forecast)
# --------------------------------------------------------------------------
def fetch_forecast(city: str) -> list:
    """Возвращает список кортежей (день_недели, min_temp, max_temp) на 3 дня. С кэшем."""
    try:
        geo = _geocode(city)
        if geo is None:
            return []
        lat, lon, name_ru = geo

        cache_key = (round(lat, 2), round(lon, 2), "fc3")
        hit = _weather_cache.get(cache_key)
        if not (hit and (_time.time() - hit[1]) < WEATHER_CACHE_TTL):
            weather_url = (
                f"https://api.open-meteo.com/v1/forecast?latitude={lat}&longitude={lon}"
                f"&daily=temperature_2m_max,temperature_2m_min&timezone=auto&forecast_days=3"
            )
            w_res = http_session.get(weather_url, timeout=2.5).json()
            daily = w_res["daily"]

            weekdays = ["Пн", "Вт", "Ср", "Чт", "Пт", "Сб", "Вс"]
            result = [(name_ru, None, None)]
            for i in range(3):
                day = datetime.fromisoformat(daily["time"][i])
                wd = weekdays[day.weekday()]
                label = wd if i > 0 else "Сегодня"
                result.append((
                    label,
                    round(daily["temperature_2m_min"][i]),
                    round(daily["temperature_2m_max"][i])
                ))
            hit = (result, _time.time())
            _weather_cache[cache_key] = hit

        return hit[0]
    except Exception:
        return []

# --------------------------------------------------------------------------
# ИНСТРУМЕНТ 3: КУРС ВАЛЮТ (open.er-api.com, без ключа)
# --------------------------------------------------------------------------
CURRENCY_NAMES = {
    "USD": "доллар США", "EUR": "евро", "GBP": "фунт стерлингов",
    "CNY": "юань", "JPY": "иена", "KZT": "тенге", "TRY": "турецкая лира",
    "CHF": "швейцарский франк", "AED": "дирхам ОАЭ", "INR": "индийская рупия"
}

def fetch_currency_rates(base: str, symbols: list) -> dict:
    """Возвращает словарь {валюта: курс} в привычном виде: сколько единиц base стоит 1 единица валюты.
    Запрос делается к USD, затем пересчитывается кросс-курсом. С кэшем на 1 час."""
    try:
        base = base.upper()
        symbols = tuple(sorted(s.upper() for s in symbols if s.upper() != base))
        cache_key = (base, symbols)
        hit = _currency_cache.get(cache_key)
        if hit and (_time.time() - hit[1]) < CURRENCY_CACHE_TTL:
            return hit[0]

        url = "https://open.er-api.com/v6/latest/USD"
        res = http_session.get(url, timeout=2.5).json()
        if res.get("result") != "success":
            return {}
        rates = res.get("rates", {})
        if base not in rates:
            return {}
        result = {}
        for s in symbols:
            if s in rates and rates[s]:
                # Сколько base в 1 единице s: (base/USD) / (s/USD)
                result[s] = rates[base] / rates[s]
        _currency_cache[cache_key] = (result, _time.time())
        return result
    except Exception:
        return {}

# --------------------------------------------------------------------------
# ИНСТРУМЕНТ 4: КАЛЕНДАРЬ МЕСЯЦА
# --------------------------------------------------------------------------
def build_calendar_grid(year: int, month: int) -> list:
    """Строит сетку календаря: список недель, где каждая неделя — список из 7 чисел (0 = пустая ячейка)."""
    import calendar
    cal = calendar.Calendar(firstweekday=0)  # неделя с понедельника
    return cal.monthdayscalendar(year, month)

# --------------------------------------------------------------------------
# ИНСТРУМЕНТ 5: ГЕНЕРАТОР ПАРОЛЕЙ
# --------------------------------------------------------------------------
import string
import secrets

CHAR_SETS = {
    "lowercase": string.ascii_lowercase,
    "uppercase": string.ascii_uppercase,
    "digits": string.digits,
    "symbols": "!@#$%^&*()-_=+[]{}<>?"
}

def generate_password(length: int = 16, use_lowercase: bool = True, use_uppercase: bool = True,
                      use_digits: bool = True, use_symbols: bool = True) -> str:
    """Генерирует криптостойкий пароль с гарантированным наличием каждой выбранной группы символов."""
    alphabet = ""
    required = []
    if use_lowercase:
        alphabet += CHAR_SETS["lowercase"]
        required.append(secrets.choice(CHAR_SETS["lowercase"]))
    if use_uppercase:
        alphabet += CHAR_SETS["uppercase"]
        required.append(secrets.choice(CHAR_SETS["uppercase"]))
    if use_digits:
        alphabet += CHAR_SETS["digits"]
        required.append(secrets.choice(CHAR_SETS["digits"]))
    if use_symbols:
        alphabet += CHAR_SETS["symbols"]
        required.append(secrets.choice(CHAR_SETS["symbols"]))

    if not alphabet:
        alphabet = CHAR_SETS["lowercase"] + CHAR_SETS["digits"]
        required = [secrets.choice(CHAR_SETS["lowercase"]), secrets.choice(CHAR_SETS["digits"])]

    length = max(length, len(required))
    remaining = length - len(required)
    password_chars = required + [secrets.choice(alphabet) for _ in range(remaining)]
    secrets.SystemRandom().shuffle(password_chars)
    return "".join(password_chars)


# --------------------------------------------------------------------------
# ОПРЕДЕЛЕНИЕ ИНСТРУМЕНТОВ (Tools) ДЛЯ ИИ
# --------------------------------------------------------------------------
tools_definition = [
    {
        "type": "function",
        "function": {
            "name": "get_weather",
            "description": "Получить текущую погоду для указанного города.",
            "parameters": {
                "type": "object",
                "properties": {
                    "city": {"type": "string", "description": "Название города, например: Москва, Лондон"}
                },
                "required": ["city"]
            }
        }
    },
    {
        "type": "function",
        "function": {
            "name": "get_random_number",
            "description": "Сгенерировать случайное число в заданном диапазоне.",
            "parameters": {
                "type": "object",
                "properties": {
                    "min_val": {"type": "integer", "default": 1, "description": "Минимальное значение"},
                    "max_val": {"type": "integer", "default": 100, "description": "Максимальное значение"}
                }
            }
        }
    },
    {
        "type": "function",
        "function": {
            "name": "set_countdown",
            "description": "Установить таймер обратного отсчета на определенное количество секунд или минут.",
            "parameters": {
                "type": "object",
                "properties": {
                    "duration_seconds": {"type": "integer", "description": "Продолжительность таймера в секундах"}
                },
                "required": ["duration_seconds"]
            }
        }
    },
    {
        "type": "function",
        "function": {
            "name": "get_weather_forecast",
            "description": "Получить прогноз погоды на 3 дня для указанного города.",
            "parameters": {
                "type": "object",
                "properties": {
                    "city": {"type": "string", "description": "Название города, например: Москва, Лондон"}
                },
                "required": ["city"]
            }
        }
    },
    {
        "type": "function",
        "function": {
            "name": "get_currency_rates",
            "description": "Получить актуальный курс валют. Если пользователь не указал валюты, используй разумные значения по умолчанию (USD, EUR, CNY к RUB).",
            "parameters": {
                "type": "object",
                "properties": {
                    "base": {"type": "string", "description": "Базовая валюта (код: RUB, USD, EUR и т.д.). По умолчанию RUB."},
                    "symbols": {
                        "type": "array",
                        "items": {"type": "string"},
                        "description": "Список кодов валют, для которых показать курс, например: ['USD', 'EUR', 'CNY']. Максимум 3-4 валюты."
                    }
                },
                "required": ["base"]
            }
        }
    },
    {
        "type": "function",
        "function": {
            "name": "show_calendar",
            "description": "Показать календарь на текущий или указанный месяц и год.",
            "parameters": {
                "type": "object",
                "properties": {
                    "year": {"type": "integer", "description": "Год, например 2026. Если не указан — текущий."},
                    "month": {"type": "integer", "description": "Месяц (1-12). Если не указан — текущий."}
                }
            }
        }
    },
    {
        "type": "function",
        "function": {
            "name": "show_current_time",
            "description": "Показать текущее время на экране устройства (работающие часы). Если пользователь не указал часовой пояс или город, используй Europe/Moscow.",
            "parameters": {
                "type": "object",
                "properties": {
                    "timezone": {
                        "type": "string",
                        "description": "Часовой пояс в формате IANA, например: Europe/Moscow, Europe/London, Asia/Tokyo. По умолчанию Europe/Moscow."
                    }
                }
            }
        }
    },
    {
        "type": "function",
        "function": {
            "name": "generate_password_tool",
            "description": "Сгенерировать надежный пароль и показать его на экране. Ты обязан сам выбрать оптимальную длину и набор символов в зависимости от назначения, которое указал пользователь (Wi-Fi, сайт, банковский аккаунт и т.д.).",
            "parameters": {
                "type": "object",
                "properties": {
                    "length": {"type": "integer", "description": "Длина пароля. Для Wi-Fi или банковских аккаунтов — 20-24, для сайтов — 14-18."},
                    "use_lowercase": {"type": "boolean", "description": "Использовать строчные буквы (по умолчанию true)"},
                    "use_uppercase": {"type": "boolean", "description": "Использовать заглавные буквы (по умолчанию true)"},
                    "use_digits": {"type": "boolean", "description": "Использовать цифры (по умолчанию true)"},
                    "use_symbols": {"type": "boolean", "description": "Использовать спецсимволы (по умолчанию true для Wi-Fi и критичных аккаунтов)"}
                }
            }
        }
    }
]

# --------------------------------------------------------------------------
# ЭНДПОИНТ ГОЛОСОВОЙ КОМАНДЫ (WAV с ESP32 -> STT -> ИИ)
# --------------------------------------------------------------------------
@app.post("/voice")
async def process_voice(file: UploadFile = File(..., description="WAV-файл записи с микрофона")):
    """Принимает WAV с устройства, распознаёт речь (ru) и передаёт текст в ИИ-диспетчер."""
    wav_bytes = await file.read()
    if not wav_bytes:
        return JSONResponse(status_code=400, content={"error": "Пустой аудиофайл"})

    text = transcribe_wav(wav_bytes)
    if not text:
        return JSONResponse(status_code=400, content={"error": "Не удалось распознать речь"})

    print(f"Голосовая команда распознана: {text}")
    return await process_text(text=text)


# --------------------------------------------------------------------------
# ГЛАВНЫЙ ЭНДПОИНТ ДЛЯ ESP32
# --------------------------------------------------------------------------
@app.get("/command")
async def process_command(text: str = Query(..., description="Текстовый промт от устройства")):
    return await process_text(text=text)



async def process_text(text: str = Query(..., description="Текстовый промт от устройства")):
    """Общая логика: текст -> ИИ с tool calling -> картинка RGB565 или JSON-команда."""
    headers = {
        "Authorization": f"Bearer {LLM_TOKEN}",
        "Content-Type": "application/json"
    }
    
    payload = {
        "model": LLM_MODEL,
        "messages": [
            {"role": "system", "content": "Ты — диспетчер команд умного устройства. Твоя задача — строго вызывать нужные функции (tool calling) на основе запросов пользователя."},
            {"role": "user", "content": text}
        ],
        "tools": tools_definition,
        "tool_choice": "auto"
    }

    try:
        response = requests.post(f"{LLM_API_URL}/chat/completions", json=payload, headers=headers, timeout=10)
        res_json = response.json()
        
        # Проверяем, вызвала ли модель функцию
        message = res_json["choices"][0]["message"]
        
        if "tool_calls" in message and message["tool_calls"]:
            # Берем первую вызванную функцию из списка
            tool_call = message["tool_calls"][0] 
            func_name = tool_call["function"]["name"]
            
            # Безопасно парсим аргументы ИИ (они приходят в виде JSON-строки)
            import json
            try:
                arguments = json.loads(tool_call["function"]["arguments"])
            except Exception:
                arguments = eval(tool_call["function"]["arguments"]) # резервный вариант
            
            print(f"ИИ вызвал функцию {func_name} с аргументами: {arguments}")

            # --- СЦЕНАРИЙ 1: ПОГОДА ---
            if func_name == "get_weather":
                city = arguments.get("city", "Москва")
                weather_text = fetch_weather(city)
                
                img, draw = create_base_image(bg_color=(10, 40, 70))
                draw_text_sharp(img, (10, 20), weather_text, fill=(255, 255, 255), font=get_default_font(18))

                current_time = datetime.now().strftime("%H:%M:%S")
                draw_text_sharp(img, (10, HEIGHT - 28), f"Обновлено: {current_time}", fill=(150, 150, 150), font=get_default_font(13))
                
                return stream_image(img)
                
            # --- СЦЕНАРИЙ 2: СЛУЧАЙНОЕ ЧИСЛО ---
            elif func_name == "get_random_number":
                min_v = arguments.get("min_val", 1)
                max_v = arguments.get("max_val", 100)
                rand_num = random.randint(min_v, max_v)
                
                img, draw = create_base_image(bg_color=(40, 10, 50))
                draw_text_sharp(img, (10, 20), f"Число ({min_v}-{max_v}):", fill=(200, 200, 200), font=get_default_font(18))
                draw_text_sharp(img, (40, 70), str(rand_num), fill=(0, 255, 0), font=get_default_font(60))
                
                return stream_image(img)

            # --- СЦЕНАРИЙ 3: ТАЙМЕР ОБРАТНОГО ОТСЧЕТА ---
            elif func_name == "set_countdown":
                duration = arguments.get("duration_seconds", 60)
                return JSONResponse({
                    "type": "action",
                    "command": "countdown",
                    "duration_seconds": duration
                })

            # --- СЦЕНАРИЙ 3.1: ТЕКУЩЕЕ ВРЕМЯ (работающие часы на устройстве) ---
            elif func_name == "show_current_time":
                from zoneinfo import ZoneInfo
                tz_name = arguments.get("timezone") or "Europe/Moscow"
                try:
                    tz = ZoneInfo(tz_name)
                except Exception:
                    tz = ZoneInfo("Europe/Moscow")
                    tz_name = "Europe/Moscow"
                now_utc = datetime.now(ZoneInfo("UTC"))
                epoch = int(now_utc.timestamp())
                # Смещение с учётом летнего/зимнего времени
                offset_seconds = int(tz.utcoffset(now_utc).total_seconds())
                print(f"Часы: {tz_name}, UTC={epoch}, offset={offset_seconds}")
                return JSONResponse({
                    "type": "action",
                    "command": "clock",
                    "epoch_utc": epoch,
                    "offset_seconds": offset_seconds,
                    "timezone": tz_name
                })

            # --- СЦЕНАРИЙ 4: ПРОГНОЗ ПОГОДЫ НА 3 ДНЯ ---
            elif func_name == "get_weather_forecast":
                city = arguments.get("city", "Москва")
                forecast = fetch_forecast(city)

                if not forecast:
                    img, draw = create_base_image(bg_color=(60, 10, 10))
                    draw_text_sharp(img, (10, 20), f"Город {city} не найден", fill=(255, 100, 100), font=get_default_font(18))
                    return stream_image(img)

                img, draw = create_base_image(bg_color=(10, 40, 70))
                city_name, _, _ = forecast[0]
                draw_text_sharp(img, (10, 12), f"Прогноз: {city_name}", fill=(0, 255, 255), font=get_default_font(20))

                # Три колонки по дням
                days = forecast[1:]
                col_width = WIDTH // 3
                for i, (label, tmin, tmax) in enumerate(days):
                    x = i * col_width
                    if i > 0:
                        draw.line([(x, 45), (x, HEIGHT - 10)], fill=(40, 90, 120), width=1)
                    cx = x + col_width // 2
                    color = (255, 255, 120) if i == 0 else (255, 255, 255)
                    draw_text_sharp(img, (cx - 25, 50), label, fill=color, font=get_default_font(18))
                    draw_text_sharp(img, (cx - 45, 85), f"{tmax}°", fill=(255, 160, 60), font=get_default_font(26))
                    draw_text_sharp(img, (cx - 45, 125), f"{tmin}°", fill=(120, 180, 255), font=get_default_font(22))

                return stream_image(img)

            # --- СЦЕНАРИЙ 5: КУРС ВАЛЮТ ---
            elif func_name == "get_currency_rates":
                base = arguments.get("base", "RUB")
                symbols = arguments.get("symbols") or ["USD", "EUR", "CNY"]
                rates = fetch_currency_rates(base, symbols)

                img, draw = create_base_image(bg_color=(15, 45, 25))
                if not rates:
                    draw_text_sharp(img, (10, 20), "Ошибка получения курсов", fill=(255, 100, 100), font=get_default_font(18))
                    return stream_image(img)

                draw_text_sharp(img, (10, 12), f"Курс ({base.upper()}):", fill=(0, 255, 255), font=get_default_font(20))
                y = 50
                for i, (cur, rate) in enumerate(rates.items()):
                    cur_name = CURRENCY_NAMES.get(cur.upper(), cur.upper())
                    rate_str = f"{rate:.2f}" if rate >= 1 else f"{rate:.4f}"
                    color = (255, 255, 255) if i % 2 == 0 else (200, 230, 200)
                    draw_text_sharp(img, (14, y), f"{cur} ({cur_name})", fill=(170, 200, 170), font=get_default_font(16))
                    draw_text_sharp(img, (210, y), rate_str, fill=color, font=get_default_font(20))
                    y += 34

                current_time = datetime.now().strftime("%H:%M")
                draw_text_sharp(img, (10, HEIGHT - 28), f"Обновлено: {current_time}", fill=(120, 150, 120), font=get_default_font(13))
                return stream_image(img)

            # --- СЦЕНАРИЙ 7: ГЕНЕРАТОР ПАРОЛЕЙ ---
            elif func_name == "generate_password_tool":
                length = arguments.get("length") or 16
                length = max(8, min(int(length), 24))  # ограничения под экран
                pwd = generate_password(
                    length=length,
                    use_lowercase=arguments.get("use_lowercase", True),
                    use_uppercase=arguments.get("use_uppercase", True),
                    use_digits=arguments.get("use_digits", True),
                    use_symbols=arguments.get("use_symbols", True)
                )

                img, draw = create_base_image(bg_color=(50, 20, 10))
                draw_text_sharp(img, (10, 12), f"Пароль ({length} симв.):", fill=(0, 255, 255), font=get_default_font(18))

                # Пароль крупным шрифтом; при длине > 12 разбиваем на 2 строки
                mono = get_default_font(26 if length <= 14 else 22)
                if length <= 12:
                    draw_text_sharp(img, (14, 60), pwd, fill=(0, 255, 100), font=mono)
                else:
                    half = (length + 1) // 2
                    draw_text_sharp(img, (14, 50), pwd[:half], fill=(0, 255, 100), font=mono)
                    draw_text_sharp(img, (14, 90), pwd[half:], fill=(0, 255, 100), font=mono)

                current_time = datetime.now().strftime("%H:%M:%S")
                draw_text_sharp(img, (10, HEIGHT - 28), f"Сгенерирован: {current_time}", fill=(150, 150, 150), font=get_default_font(13))
                return stream_image(img)

            # --- СЦЕНАРИЙ 6: КАЛЕНДАРЬ ---
            elif func_name == "show_calendar":
                now = datetime.now()
                year = arguments.get("year") or now.year
                month = arguments.get("month") or now.month
                weeks = build_calendar_grid(year, month)

                img, draw = create_base_image(bg_color=(30, 30, 55))
                months_ru = ["Январь", "Февраль", "Март", "Апрель", "Май", "Июнь",
                             "Июль", "Август", "Сентябрь", "Октябрь", "Ноябрь", "Декабрь"]
                title = f"{months_ru[month - 1]} {year}"
                draw_text_sharp(img, (10, 10), title, fill=(0, 255, 255), font=get_default_font(22))

                # Заголовки дней недели
                weekdays = ["Пн", "Вт", "Ср", "Чт", "Пт", "Сб", "Вс"]
                cell_w = (WIDTH - 20) // 7
                x0 = 10
                for j, wd in enumerate(weekdays):
                    color = (255, 120, 120) if j >= 5 else (180, 180, 200)
                    draw_text_sharp(img, (x0 + j * cell_w + 6, 45), wd, fill=color, font=get_default_font(14))

                # Сетка дней, сегодняшний день выделен кружком
                y = 66
                today = now.day if (year == now.year and month == now.month) else 0
                for week in weeks:
                    for j, day in enumerate(week):
                        if day == 0:
                            continue
                        if day == today:
                            cx = x0 + j * cell_w + cell_w // 2
                            draw.ellipse([(cx - 13, y - 4), (cx + 13, y + 18)], outline=(0, 255, 0), width=2)
                        color = (255, 255, 255) if j < 5 else (255, 150, 150)
                        draw_text_sharp(img, (x0 + j * cell_w + 6, y), str(day), fill=color, font=get_default_font(16))
                    y += 24

                return stream_image(img)
                img, draw = create_base_image(bg_color=(10, 40, 70))
                city_name, _, _ = forecast[0]
                draw_text_sharp(img, (10, 12), f"Прогноз: {city_name}", fill=(0, 255, 255), font=get_default_font(20))

                # Три колонки по дням
                days = forecast[1:]
                col_width = WIDTH // 3
                for i, (label, tmin, tmax) in enumerate(days):
                    x = i * col_width
                    if i > 0:
                        draw.line([(x, 45), (x, HEIGHT - 10)], fill=(40, 90, 120), width=1)
                    cx = x + col_width // 2
                    color = (255, 255, 120) if i == 0 else (255, 255, 255)
                    draw_text_sharp(img, (cx - 25, 50), label, fill=color, font=get_default_font(18))
                    draw_text_sharp(img, (cx - 45, 85), f"{tmax}°", fill=(255, 160, 60), font=get_default_font(26))
                    draw_text_sharp(img, (cx - 45, 125), f"{tmin}°", fill=(120, 180, 255), font=get_default_font(22))

                return stream_image(img)
                
        # Если модель просто ответила текстом (fallback)
        img, draw = create_base_image()
        fallback_text = message.get("content") or "Неизвестный запрос"
        if not isinstance(fallback_text, str):
            fallback_text = "Неизвестный запрос"
        draw_text_sharp(img, (10, 20), fallback_text, fill=(255, 255, 255), font=get_default_font(16))
        return stream_image(img)

    except Exception as e:
        import traceback
        traceback.print_exc()
        return JSONResponse(status_code=500, content={"error": f"Internal server error: {str(e)}"})
