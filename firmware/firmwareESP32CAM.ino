#include "esp_camera.h"
#include <WiFi.h>
#include <PubSubClient.h>
#include "esp_http_server.h"

const char* WIFI_SSID = "TIGO-C00F";
const char* WIFI_PASSWORD = "4D9697511734";
const char* MQTT_BROKER = "192.168.0.8";
const int MQTT_PORT = 1883;
const char* DEVICE_ID = "robotica-camera-01";

#define PIR_PIN 13
#define PWDN_GPIO_NUM 32
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM 0
#define SIOD_GPIO_NUM 26
#define SIOC_GPIO_NUM 27
#define Y9_GPIO_NUM 35
#define Y8_GPIO_NUM 34
#define Y7_GPIO_NUM 39
#define Y6_GPIO_NUM 36
#define Y5_GPIO_NUM 21
#define Y4_GPIO_NUM 19
#define Y3_GPIO_NUM 18
#define Y2_GPIO_NUM 5
#define VSYNC_GPIO_NUM 25
#define HREF_GPIO_NUM 23
#define PCLK_GPIO_NUM 22

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);

const char* TOPIC_EVENTS = "lab/camera/events";
const char* TOPIC_STATUS = "lab/camera/status";

bool lastPirState = false;
bool candidatePirState = false;

unsigned long lastPirChange = 0;
unsigned long lastStatusPublish = 0;
unsigned long lastMQTTAttempt = 0;
unsigned long lastWiFiAttempt = 0;

const unsigned long PIR_DEBOUNCE_MS = 100;
const unsigned long STATUS_INTERVAL_MS = 20000;
const unsigned long MQTT_RETRY_MS = 5000;
const unsigned long WIFI_RETRY_MS = 10000;

bool systemReady = false;

httpd_handle_t camera_httpd = NULL;
httpd_handle_t stream_httpd = NULL;

static const char* STREAM_CONTENT_TYPE = "multipart/x-mixed-replace; boundary=frame";
static const char* STREAM_BOUNDARY = "--frame\r\n";
static const char* STREAM_PART = "Content-Type: image/jpeg\r\n" "Content-Length: %u\r\n\r\n";

static esp_err_t index_handler(httpd_req_t* req) {
  String streamUrl = "http://" + WiFi.localIP().toString() + ":81/stream";
  String html = R"HTML(
    <!DOCTYPE html>
    <html>
      <head>
        <meta name="viewport" content="width=device-width, initial-scale=1">
        <title>Robotica Camera</title>
        <style>
          body {
            font-family: Arial, sans-serif;
            text-align: center;
            background: #111;
            color: white;
            margin: 0;
            padding: 20px;
          }

          h2 {
            margin-top: 25px;
          }

          p {
            color: #ccc;
          }

          img {
            width: 95%;
            max-width: 640px;
            border-radius: 10px;
            margin-top: 15px;
          }
        </style>
      </head>

      <body>
        <h2>Registro de Ingresos - Laboratorio</h2>
        <p>Camara ESP32-CAM activa</p>
        <img src="STREAM_URL" alt="Camara en vivo">
      </body>
    </html>
  )HTML";

  html.replace("STREAM_URL", streamUrl);
  httpd_resp_set_type(req, "text/html");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
  httpd_resp_send(req, html.c_str(), HTTPD_RESP_USE_STRLEN);
  
  return ESP_OK;
}

static esp_err_t stream_handler(httpd_req_t* req) {
  esp_err_t res = ESP_OK;
  camera_fb_t* fb = NULL;
  char part_buf[128];

  res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);

  if (res != ESP_OK) {
    return res;
  }

  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store");
  httpd_resp_set_hdr(req, "Pragma", "no-cache");

  Serial.println("[STREAM] Cliente conectado");

  while (true) {
    fb = esp_camera_fb_get();

    if (fb == NULL) {
      Serial.println("[STREAM] Error obteniendo fotograma");
      res = ESP_FAIL;
      break;
    }

    if (fb->format != PIXFORMAT_JPEG) {
      Serial.println("[STREAM] Formato de imagen incorrecto");
      esp_camera_fb_return(fb);
      fb = NULL;
      res = ESP_FAIL;
      break;
    }

    size_t hlen = snprintf(
      part_buf,
      sizeof(part_buf),
      STREAM_PART,
      (unsigned int)fb->len);

    res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));

    if (res == ESP_OK) {
      res = httpd_resp_send_chunk(req, part_buf, hlen);
    }

    if (res == ESP_OK) {
      res = httpd_resp_send_chunk(req, (const char*)fb->buf, fb->len);
    }

    esp_camera_fb_return(fb);
    fb = NULL;

    if (res != ESP_OK) {
      Serial.println("[STREAM] Error enviando fotograma");
      break;
    }

    res = httpd_resp_send_chunk(req, "\r\n", 2);

    if (res != ESP_OK) {
      Serial.println("[STREAM] Cliente desconectado");
      break;
    }

    vTaskDelay(pdMS_TO_TICKS(10));
  }

  if (fb != NULL) {
    esp_camera_fb_return(fb);
  }

  Serial.println("[STREAM] Conexion finalizada");

  return res;
}

void startCameraServer() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();

  config.server_port = 80;
  config.ctrl_port = 32768;
  config.max_uri_handlers = 4;
  config.max_open_sockets = 4;
  config.lru_purge_enable = true;
  config.stack_size = 6144;

  httpd_uri_t index_uri = {};

  index_uri.uri = "/";
  index_uri.method = HTTP_GET;
  index_uri.handler = index_handler;
  index_uri.user_ctx = NULL;

  esp_err_t result = httpd_start(&camera_httpd, &config);

  if (result == ESP_OK) {

    result = httpd_register_uri_handler(camera_httpd, &index_uri);

    if (result == ESP_OK) {
      Serial.println("[HTTP] Servidor web iniciado en puerto 80");
    } else {
      Serial.printf("[HTTP] Error registrando pagina: 0x%x\n", result);
    }

  } else {
    Serial.printf("[HTTP] Error iniciando servidor: 0x%x\n", result);
  }

  httpd_config_t stream_config = HTTPD_DEFAULT_CONFIG();

  stream_config.server_port = 81;
  stream_config.ctrl_port = 32769;
  stream_config.max_uri_handlers = 4;
  stream_config.max_open_sockets = 2;
  stream_config.backlog_conn = 2;
  stream_config.lru_purge_enable = true;
  stream_config.recv_wait_timeout = 5;
  stream_config.send_wait_timeout = 10;
  stream_config.stack_size = 8192;

  httpd_uri_t stream_uri = {};

  stream_uri.uri = "/stream";
  stream_uri.method = HTTP_GET;
  stream_uri.handler = stream_handler;
  stream_uri.user_ctx = NULL;

  result = httpd_start(&stream_httpd, &stream_config);

  if (result == ESP_OK) {
    result = httpd_register_uri_handler(stream_httpd, &stream_uri);

    if (result == ESP_OK) {
      Serial.println("[HTTP] Stream MJPEG iniciado en puerto 81");
    } else {
      Serial.printf("[HTTP] Error registrando stream: 0x%x\n", result);
    }

  } else {
    Serial.printf("[HTTP] Error iniciando stream: 0x%x\n", result);
  }
}

bool initializeCamera() {
  camera_config_t config = {};

  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 10000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size = FRAMESIZE_QVGA;
  config.jpeg_quality = 15;

  if (psramFound()) {
    Serial.println("[CAMARA] PSRAM detectada");
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.fb_count = 2;
    config.grab_mode = CAMERA_GRAB_LATEST;
  } else {
    Serial.println("[CAMARA] PSRAM no detectada");
    config.fb_location = CAMERA_FB_IN_DRAM;
    config.fb_count = 1;
    config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  }

  esp_err_t err = esp_camera_init(&config);

  if (err != ESP_OK) {
    Serial.printf("[CAMARA] Error al inicializar: 0x%x\n", err);
    return false;
  }

  Serial.println("[CAMARA] Inicializada correctamente");

  sensor_t* sensor = esp_camera_sensor_get();

  if (sensor != NULL) {
    sensor->set_framesize(sensor, FRAMESIZE_QVGA);
    Serial.println("[CAMARA] QVGA configurada");
  }

  return true;
}

bool connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("[WIFI] Conectando");
  unsigned long inicio = millis();

  while (WiFi.status() != WL_CONNECTED && millis() - inicio < 20000) {
    delay(500);
    Serial.print(".");
  }

  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("[WIFI] Conexion establecida");
    Serial.print("[WIFI] IP de la camara: ");
    Serial.println(WiFi.localIP());
    Serial.print("[CAMARA] Pagina: http://");
    Serial.println(WiFi.localIP());
    Serial.print("[CAMARA] Stream: http://");
    Serial.print(WiFi.localIP());
    Serial.println(":81/stream");
    return true;
  } else {
    Serial.println("[WIFI] No se pudo conectar");
    return false;
  }
}

void publishStatus() {
  if (!mqttClient.connected()) {
    return;
  }

  String streamUrl = "http://" + WiFi.localIP().toString() + ":81/stream";
  char payload[384];
  snprintf(payload, sizeof(payload), "{\"device_id\":\"%s\"," "\"status\":\"online\"," "\"stream_url\":\"%s\"}", DEVICE_ID, streamUrl.c_str());

  if (mqttClient.publish(TOPIC_STATUS, payload)) {
    Serial.println("[MQTT] Estado online publicado");
  } else {
    Serial.println("[MQTT] Error publicando estado");
  }
}

void publishPirEvent(const char* eventType) {
  if (!mqttClient.connected()) {
    Serial.println("[MQTT] Sin conexion. Evento no publicado");
    return;
  }

  char eventId[64];
  char payload[384];

  snprintf(eventId, sizeof(eventId), "evt-%lu", (unsigned long)millis());
  snprintf(payload, sizeof(payload), "{\"device_id\":\"%s\"," "\"event_id\":\"%s\"," "\"event_type\":\"%s\"}", DEVICE_ID, eventId, eventType);

  if (mqttClient.publish(TOPIC_EVENTS, payload)) {
    Serial.print("[MQTT] Evento publicado: ");
    Serial.println(eventType);
  } else {
    Serial.println("[MQTT] Error publicando evento");
  }
}

void connectMQTT() {
  if (mqttClient.connected()) {
    return;
  }

  if (WiFi.status() != WL_CONNECTED) {
    return;
  }

  if (millis() - lastMQTTAttempt < MQTT_RETRY_MS) {
    return;
  }

  lastMQTTAttempt = millis();

  Serial.print("[MQTT] Conectando al broker...");

  String clientId = "ESP32CAM-";
  clientId += String((uint32_t)ESP.getEfuseMac(), HEX);

  if (mqttClient.connect(clientId.c_str())) {
    Serial.println(" conectado");
    publishStatus();
    lastStatusPublish = millis();
  } else {
    Serial.print(" error: ");
    Serial.println(mqttClient.state());
  }
}

void readPIR() {
  bool reading = digitalRead(PIR_PIN);

  if (reading != candidatePirState) {
    candidatePirState = reading;
    lastPirChange = millis();
  }

  if (candidatePirState != lastPirState && millis() - lastPirChange >= PIR_DEBOUNCE_MS) {
    lastPirState = candidatePirState;

    if (lastPirState) {
      Serial.println("[PIR] MOVIMIENTO DETECTADO");
      publishPirEvent("motion_detected");
    } else {
      Serial.println("[PIR] SIN MOVIMIENTO");
      publishPirEvent("presence_cleared");
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println();
  Serial.println(" REGISTRO DE INGRESOS - LAB");
  pinMode(PIR_PIN, INPUT);
  candidatePirState = digitalRead(PIR_PIN);
  lastPirState = candidatePirState;
  lastPirChange = millis();
  Serial.println("[PIR] Sensor inicializado");
  if (!initializeCamera()) {
    Serial.println("[ERROR] No se pudo iniciar la camara");
    return;
  }

  if (!connectWiFi()) {
    Serial.println("[WIFI] Se continuara intentando conectar");
  }

  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setBufferSize(512);
  mqttClient.setKeepAlive(30);
  mqttClient.setSocketTimeout(3);
  startCameraServer();
  Serial.println("[SISTEMA] Inicializacion completada");
  systemReady = true;
}

void loop() {
  if (!systemReady) {
    delay(1000);
    return;
  }

  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWiFiAttempt >= WIFI_RETRY_MS) {
      lastWiFiAttempt = millis();
      Serial.println("[WIFI] Conexion perdida. Reconectando...");
      WiFi.reconnect();
    }
  } else {
    if (!mqttClient.connected()) {
      connectMQTT();
    } else {
      mqttClient.loop();
    }

    if (mqttClient.connected() && millis() - lastStatusPublish >= STATUS_INTERVAL_MS) {
      publishStatus();
      lastStatusPublish = millis();
    }
  }

  readPIR();
  delay(5);
}