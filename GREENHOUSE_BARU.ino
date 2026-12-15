#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <DHT.h>

// =========================================================================
// 1. KREDENSIAL WI-FI & EMQX CLOUD
// =========================================================================
const char* WIFI_SSID         = "Halo";
const char* WIFI_PASSWORD     = "123456789";

const char* MQTT_BROKER       = "iaa1a1da.ala.asia-southeast1.emqxsl.com";
const int   MQTT_PORT         = 8883;
const char* MQTT_USER         = "GREENHOUSE";
const char* MQTT_PASS         = "123456789";
const char* MQTT_TOPIC        = "smartgreenhouse/project01/data";
const char* MQTT_TOPIC_STATUS = "smartgreenhouse/project01/status";
const char* MQTT_TOPIC_CMD    = "smartgreenhouse/project01/cmd";

// =========================================================================
// 2. PARAMETER AMBANG BATAS & DURASI OVERRIDE
// =========================================================================
const float SUHU_KIPAS_ON   = 29.0; // Kipas ON jika suhu > 29.0 °C
const float SUHU_KIPAS_OFF  = 28.0; // Kipas OFF jika suhu < 28.0 °C

const float LEMBAB_FOG_ON   = 65.0; // Fogger ON jika kelembaban < 65.0 %
const float LEMBAB_FOG_OFF  = 70.0; // Fogger OFF jika kelembaban > 70.0 %

const float SUHU_ALARM_ON   = 30.0; // Buzzer malam ON jika suhu > 30.0 °C
const float SUHU_ALARM_OFF  = 25.0; // Buzzer malam OFF jika suhu < 25.0 °C

// Toleransi gagal baca sensor berturut-turut sebelum aktuator dipaksa OFF (~6 detik)
const int MAKS_ERROR_BERTURUT = 3;

// Durasi override tombol ON/OFF dari web sebelum kembali ke sensor (5 detik)
const unsigned long DURASI_OVERRIDE = 5000;

// =========================================================================
// 3. KONFIGURASI PIN ESP32 & LOGIKA MODUL
// =========================================================================
#define PIN_DHT     4   // Pin Data Sensor DHT22 (GPIO 4 aman saat booting)
#define PIN_LDR     13  // Pin Digital Output (DO) Modul LDR
#define PIN_RELAY1  27  // Relay Channel 1 -> 2 Kipas DC (Terminal COM & NO)
#define PIN_RELAY2  26  // Relay Channel 2 -> Fogger Ultrasonic (Terminal COM & NO)
#define PIN_BUZZER  19  // Buzzer Aktif Alarm Malam
// Pin I2C LCD menggunakan GPIO 21 (SDA) dan GPIO 22 (SCL)

#define TIPE_DHT    DHT22

LiquidCrystal_I2C lcd(0x27, 16, 2);
bool lcdSiap = false;

// Modul Relay 2-Channel Songle (Active-LOW) pada terminal COM & NO:
#define RELAY_ON    LOW
#define RELAY_OFF   HIGH

// Logika Modul LDR: HIGH = Malam (Gelap), LOW = Siang (Terang)
#define KONDISI_MALAM HIGH

// =========================================================================
// 4. TIMER & VARIABEL SISTEM
// =========================================================================
const unsigned long INTERVAL_DHT            = 2000;  // Baca DHT22 tiap 2 detik
const unsigned long DEBOUNCE_LDR            = 3000;  // Cahaya stabil 3 detik untuk ganti mode
const unsigned long INTERVAL_BUZZER         = 500;   // Kecepatan kedip alarm (0.5 detik)
const unsigned long INTERVAL_LCD            = 500;   // Refresh LCD & Serial (0.5 detik)
const unsigned long INTERVAL_WIFI_RECONNECT = 15000; // Jeda reconnect Wi-Fi (15 detik)
const unsigned long INTERVAL_MQTT_RECONNECT = 5000;  // Jeda reconnect MQTT (5 detik)

DHT dht(PIN_DHT, TIPE_DHT);
WiFiClientSecure espClient;
PubSubClient mqttClient(espClient);

// Mutex untuk sinkronisasi data antara Core 1 (Sensor/Kontrol) dan Core 0 (MQTT)
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

float suhu   = 0.0;
float lembab = 0.0;
bool sensorError = false;
int  errorBerturutan = 0;

bool isMalam = false;
bool statusLDRTerakhir = false;
unsigned long waktuPerubahanLDR = 0;

// Status hasil perhitungan otomatis dari sensor
bool autoKipas    = false;
bool autoFogger   = false;

// Status akhir aktuator yang dieksekusi ke hardware
bool statusKipas  = false;
bool statusFogger = false;
bool statusBuzzer = false;

// Variabel timer override sementara dari web (5 detik)
bool overrideKipasAktif             = false;
bool overrideKipasNilai             = false;
unsigned long waktuMulaiOverrideKipas = 0;

bool overrideFoggerAktif             = false;
bool overrideFoggerNilai             = false;
unsigned long waktuMulaiOverrideFogger = 0;

// Buffer perintah masuk dari Core 0 (MQTT Subscribe) menuju Core 1
volatile bool adaPerintahBaru = false;
char cmdTarget[12] = "";
char cmdAksi[8]    = "";

// Variabel snapshot untuk dikirim oleh Core 0 ke EMQX Cloud
volatile bool mqttTerhubung     = false;
volatile bool adaDataBaruMQTT   = false;
bool  snapError                 = false;
bool  snapMalam                 = false;
float snapSuhu                  = 0.0;
float snapLembab                = 0.0;
bool  snapKipas                 = false;
bool  snapFogger                = false;
bool  snapBuzzer                = false;
bool  snapOvKipas               = false;
bool  snapOvFogger              = false;

unsigned long waktuBacaDHTSebelumnya   = 0;
unsigned long waktuBuzzerSebelumnya    = 0;
unsigned long waktuLCDSebelumnya       = 0;
bool kondisiBeep = false;

bool cekPerangkatI2C(byte alamat) {
  Wire.beginTransmission(alamat);
  return (Wire.endTransmission() == 0);
}

// =========================================================================
// CALLBACK MQTT UNTUK MENERIMA PERINTAH TOMBOL WEB (DIJALANKAN DI CORE 0)
// =========================================================================
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  if (strcmp(topic, MQTT_TOPIC_CMD) != 0) return;

  char pesan[96];
  unsigned int len = (length < sizeof(pesan) - 1) ? length : (sizeof(pesan) - 1);
  memcpy(pesan, payload, len);
  pesan[len] = '\0';

  const char* target = nullptr;
  if (strstr(pesan, "\"kipas\"")) {
    target = "kipas";
  } else if (strstr(pesan, "\"fogger\"")) {
    target = "fogger";
  }

  const char* aksi = nullptr;
  if (strstr(pesan, "\"ON\"")) {
    aksi = "ON";
  } else if (strstr(pesan, "\"OFF\"")) {
    aksi = "OFF";
  }

  if (target != nullptr && aksi != nullptr) {
    portENTER_CRITICAL(&mux);
    strncpy(cmdTarget, target, sizeof(cmdTarget) - 1);
    cmdTarget[sizeof(cmdTarget) - 1] = '\0';
    strncpy(cmdAksi, aksi, sizeof(cmdAksi) - 1);
    cmdAksi[sizeof(cmdAksi) - 1] = '\0';
    adaPerintahBaru = true;
    portEXIT_CRITICAL(&mux);
  }
}

// =========================================================================
// TASK JARINGAN DI CORE 0 (NON-BLOCKING TERHADAP KONTROL & BUZZER)
// =========================================================================
void taskJaringan(void *pvParameters) {
  unsigned long waktuWifiSebelumnya = 0;
  unsigned long waktuMqttSebelumnya = 0;

  for (;;) {
    unsigned long sekarang = millis();

    // 1. Cek & kelola koneksi Wi-Fi
    if (WiFi.status() != WL_CONNECTED) {
      mqttTerhubung = false;
      if (sekarang - waktuWifiSebelumnya >= INTERVAL_WIFI_RECONNECT) {
        waktuWifiSebelumnya = sekarang;
        Serial.print("[WIFI] Menghubungkan ulang ke ");
        Serial.print(WIFI_SSID);
        Serial.println("...");
        WiFi.reconnect();
      }
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }

    // 2. Cek & kelola koneksi EMQX Cloud (TLS Port 8883)
    if (!mqttClient.connected()) {
      mqttTerhubung = false;
      if (sekarang - waktuMqttSebelumnya >= INTERVAL_MQTT_RECONNECT) {
        waktuMqttSebelumnya = sekarang;
        String clientId = "ESP32-GH-" + String((uint32_t)ESP.getEfuseMac(), HEX);
        Serial.print("[MQTT] Menghubungkan ke EMQX Cloud... ");

        bool terhubung = mqttClient.connect(
          clientId.c_str(),
          MQTT_USER,
          MQTT_PASS,
          MQTT_TOPIC_STATUS,
          1,
          true,
          "offline"
        );

        if (terhubung) {
          mqttTerhubung = true;
          Serial.println("TERHUBUNG!");
          mqttClient.publish(MQTT_TOPIC_STATUS, "online", true);
          mqttClient.subscribe(MQTT_TOPIC_CMD);
        } else {
          Serial.print("Gagal, rc=");
          Serial.println(mqttClient.state());
        }
      }
    } else {
      mqttTerhubung = true;
      mqttClient.loop();

      // 3. Publish data JSON terbaru jika tersedia dari Core 1
      bool kirimSekarang = false;
      bool locError, locMalam, locKipas, locFogger, locBuzzer, locOvKipas, locOvFogger;
      float locSuhu, locLembab;

      portENTER_CRITICAL(&mux);
      if (adaDataBaruMQTT) {
        kirimSekarang   = true;
        adaDataBaruMQTT = false;
        locError        = snapError;
        locMalam        = snapMalam;
        locSuhu         = snapSuhu;
        locLembab       = snapLembab;
        locKipas        = snapKipas;
        locFogger       = snapFogger;
        locBuzzer       = snapBuzzer;
        locOvKipas      = snapOvKipas;
        locOvFogger     = snapOvFogger;
      }
      portEXIT_CRITICAL(&mux);

      if (kirimSekarang) {
        if (locError) {
          mqttClient.publish(MQTT_TOPIC, "{\"error\":true}", true);
        } else {
          const char* teksFog = locFogger ? "ON" : ((!locOvFogger && !locMalam && locKipas) ? "HLD" : "OFF");
          char payloadJSON[224];
          snprintf(payloadJSON, sizeof(payloadJSON),
                   "{\"error\":false,\"mode\":\"%s\",\"suhu\":%.1f,\"lembab\":%.1f,\"kipas\":\"%s\",\"fogger\":\"%s\",\"alarm\":\"%s\",\"ovKipas\":%s,\"ovFogger\":%s}",
                   locMalam ? "MALAM" : "SIANG",
                   locSuhu,
                   locLembab,
                   locKipas ? "ON" : "OFF",
                   teksFog,
                   locBuzzer ? "ON" : "OFF",
                   locOvKipas ? "true" : "false",
                   locOvFogger ? "true" : "false");

          mqttClient.publish(MQTT_TOPIC, payloadJSON, true);
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void setup() {
  // Set status OFF sebelum pinMode OUTPUT agar relay tidak berkedip saat boot
  digitalWrite(PIN_RELAY1, RELAY_OFF);
  digitalWrite(PIN_RELAY2, RELAY_OFF);
  digitalWrite(PIN_BUZZER, LOW);

  pinMode(PIN_RELAY1, OUTPUT);
  pinMode(PIN_RELAY2, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(PIN_LDR, INPUT);

  Serial.begin(115200);
  dht.begin();

  isMalam = (digitalRead(PIN_LDR) == KONDISI_MALAM);
  statusLDRTerakhir = isMalam;

  // Inisialisasi LCD 16x2 I2C
  Wire.begin(21, 22);
  if (cekPerangkatI2C(0x27)) {
    lcd = LiquidCrystal_I2C(0x27, 16, 2);
    lcdSiap = true;
  } else if (cekPerangkatI2C(0x3F)) {
    lcd = LiquidCrystal_I2C(0x3F, 16, 2);
    lcdSiap = true;
  }

  if (lcdSiap) {
    lcd.init();
    lcd.backlight();
    lcd.setCursor(0, 0);
    lcd.print("SMART GREENHOUSE");
    lcd.setCursor(0, 1);
    lcd.print("Konek EMQX TLS..");
  }

  // Konfigurasi Wi-Fi & TLS EMQX Cloud (Port 8883)
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  espClient.setInsecure();
  espClient.setTimeout(5);
  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setBufferSize(512);
  mqttClient.setKeepAlive(15);

  // Jalankan task Wi-Fi & MQTT di Core 0 (Stack 10KB untuk TLS)
  xTaskCreatePinnedToCore(
    taskJaringan,
    "TaskMQTT",
    10240,
    NULL,
    1,
    NULL,
    0
  );

  delay(1500);
  if (lcdSiap) lcd.clear();

  Serial.println("=== SISTEM SMART GREENHOUSE (DHT22 + DUAL-CORE + OVERRIDE 5s) SIAP ===");
  waktuBacaDHTSebelumnya = millis() - INTERVAL_DHT;
}

void loop() {
  unsigned long waktuSekarang = millis();
  bool perluPublishSegera = false;

  // =======================================================================
  // 1. CEK PERINTAH OVERRIDE DARI WEB & TIMER 5 DETIK (NON-BLOCKING)
  // =======================================================================
  bool terimaCmd = false;
  char locTarget[12];
  char locAksi[8];

  portENTER_CRITICAL(&mux);
  if (adaPerintahBaru) {
    terimaCmd = true;
    adaPerintahBaru = false;
    strcpy(locTarget, cmdTarget);
    strcpy(locAksi, cmdAksi);
  }
  portEXIT_CRITICAL(&mux);

  if (terimaCmd && !sensorError) {
    bool nilaiBaru = (strcmp(locAksi, "ON") == 0);
    if (strcmp(locTarget, "kipas") == 0) {
      overrideKipasAktif      = true;
      overrideKipasNilai      = nilaiBaru;
      waktuMulaiOverrideKipas = waktuSekarang;
      perluPublishSegera      = true;
      Serial.print("[CMD] Override KIPAS -> ");
      Serial.print(nilaiBaru ? "ON" : "OFF");
      Serial.println(" (5 detik)");
    } else if (strcmp(locTarget, "fogger") == 0) {
      overrideFoggerAktif      = true;
      overrideFoggerNilai      = nilaiBaru;
      waktuMulaiOverrideFogger = waktuSekarang;
      perluPublishSegera       = true;
      Serial.print("[CMD] Override FOGGER -> ");
      Serial.print(nilaiBaru ? "ON" : "OFF");
      Serial.println(" (5 detik)");
    }
  }

  // Kembalikan otomatis ke kontrol sensor jika waktu 5 detik sudah habis
  if (overrideKipasAktif && (waktuSekarang - waktuMulaiOverrideKipas >= DURASI_OVERRIDE)) {
    overrideKipasAktif = false;
    perluPublishSegera = true;
    Serial.println("[CMD] Override KIPAS selesai -> Kembali ke sensor");
  }
  if (overrideFoggerAktif && (waktuSekarang - waktuMulaiOverrideFogger >= DURASI_OVERRIDE)) {
    overrideFoggerAktif = false;
    perluPublishSegera = true;
    Serial.println("[CMD] Override FOGGER selesai -> Kembali ke sensor");
  }

  // =======================================================================
  // 2. BACA SENSOR LDR DENGAN DEBOUNCE 3 DETIK
  // =======================================================================
  int bacaLDRMentah = digitalRead(PIN_LDR);
  bool bacaMalamSekarang = (bacaLDRMentah == KONDISI_MALAM);

  if (bacaMalamSekarang != statusLDRTerakhir) {
    waktuPerubahanLDR = waktuSekarang;
    statusLDRTerakhir = bacaMalamSekarang;
  }
  if (waktuSekarang - waktuPerubahanLDR >= DEBOUNCE_LDR) {
    if (isMalam != statusLDRTerakhir) {
      isMalam = statusLDRTerakhir;
      Serial.print("[MODE] Beralih ke mode: ");
      Serial.println(isMalam ? "MALAM" : "SIANG");
    }
  }

  // =======================================================================
  // 3. BACA DHT22 & EVALUASI LOGIKA SENSOR OTOMATIS (TIAP 2 DETIK)
  // =======================================================================
  if (waktuSekarang - waktuBacaDHTSebelumnya >= INTERVAL_DHT) {
    waktuBacaDHTSebelumnya = waktuSekarang;

    float bacaSuhu   = dht.readTemperature();
    float bacaLembab = dht.readHumidity();

    // Validasi kewajaran pembacaan DHT22 untuk menghindari angka korup (mis. 1.8°C)
    bool bacaTidakValid = isnan(bacaSuhu) || isnan(bacaLembab) ||
                          (bacaSuhu < 10.0 || bacaSuhu > 50.0) ||
                          (bacaLembab < 20.0 || bacaLembab > 100.0);

    if (bacaTidakValid) {
      errorBerturutan++;
      Serial.print("[WARN] Gagal membaca sensor DHT22 di GPIO ");
      Serial.print(PIN_DHT);
      Serial.print(" (");
      Serial.print(errorBerturutan);
      Serial.println("x berturut-turut)");

      if (errorBerturutan >= MAKS_ERROR_BERTURUT) {
        sensorError         = true;
        autoKipas           = false;
        autoFogger          = false;
        statusBuzzer        = false;
        overrideKipasAktif  = false;
        overrideFoggerAktif = false;
        perluPublishSegera  = true;
      }
    } else {
      if (sensorError) {
        Serial.println("[INFO] Sensor DHT22 kembali normal.");
      }
      errorBerturutan = 0;
      sensorError = false;
      suhu   = bacaSuhu;
      lembab = bacaLembab;

      if (isMalam) {
        // --- MODE MALAM ---
        autoKipas  = false;
        autoFogger = false;

        if (suhu > SUHU_ALARM_ON) {
          statusBuzzer = true;
        } else if (suhu < SUHU_ALARM_OFF) {
          statusBuzzer = false;
        }
      } else {
        // --- MODE SIANG (PRIORITAS KIPAS) ---
        statusBuzzer = false;

        if (suhu > SUHU_KIPAS_ON) {
          autoKipas = true;
        } else if (suhu < SUHU_KIPAS_OFF) {
          autoKipas = false;
        }

        if (autoKipas) {
          autoFogger = false;
        } else {
          if (lembab < LEMBAB_FOG_ON) {
            autoFogger = true;
          } else if (lembab > LEMBAB_FOG_OFF) {
            autoFogger = false;
          }
        }
      }

      perluPublishSegera = true;
    }
  }

  // =======================================================================
  // 4. GABUNGKAN STATUS OVERRIDE / SENSOR & EKSEKUSI KE RELAY + BUZZER
  // =======================================================================
  if (sensorError) {
    statusKipas  = false;
    statusFogger = false;
    statusBuzzer = false;
  } else {
    statusKipas  = overrideKipasAktif  ? overrideKipasNilai  : autoKipas;
    statusFogger = overrideFoggerAktif ? overrideFoggerNilai : autoFogger;
  }

  // Kirim snapshot data terbaru ke Core 0 jika ada perubahan atau siklus DHT
  if (perluPublishSegera) {
    portENTER_CRITICAL(&mux);
    snapError       = sensorError;
    snapMalam       = isMalam;
    snapSuhu        = suhu;
    snapLembab      = lembab;
    snapKipas       = statusKipas;
    snapFogger      = statusFogger;
    snapBuzzer      = statusBuzzer;
    snapOvKipas     = overrideKipasAktif;
    snapOvFogger    = overrideFoggerAktif;
    adaDataBaruMQTT = true;
    portEXIT_CRITICAL(&mux);
  }

  digitalWrite(PIN_RELAY1, statusKipas  ? RELAY_ON : RELAY_OFF);
  digitalWrite(PIN_RELAY2, statusFogger ? RELAY_ON : RELAY_OFF);

  if (statusBuzzer) {
    if (!kondisiBeep && waktuBuzzerSebelumnya == 0) {
      kondisiBeep = true;
      waktuBuzzerSebelumnya = waktuSekarang;
      digitalWrite(PIN_BUZZER, HIGH);
    } else if (waktuSekarang - waktuBuzzerSebelumnya >= INTERVAL_BUZZER) {
      waktuBuzzerSebelumnya = waktuSekarang;
      kondisiBeep = !kondisiBeep;
      digitalWrite(PIN_BUZZER, kondisiBeep ? HIGH : LOW);
    }
  } else {
    kondisiBeep = false;
    waktuBuzzerSebelumnya = 0;
    digitalWrite(PIN_BUZZER, LOW);
  }

  // =======================================================================
  // 5. UPDATE TAMPILAN LCD 16x2 & SERIAL MONITOR (TIAP 500 MS)
  // =======================================================================
  if (waktuSekarang - waktuLCDSebelumnya >= INTERVAL_LCD) {
    waktuLCDSebelumnya = waktuSekarang;

    const char* statusTeksFog = statusFogger ? "ON" : ((!overrideFoggerAktif && !isMalam && statusKipas) ? "HLD" : "OFF");
    char indikatorMQTT = mqttTerhubung ? ' ' : '!';

    if (lcdSiap) {
      if (sensorError) {
        char barisErr2[17];
        snprintf(barisErr2, sizeof(barisErr2), "Cek Kabel GPIO%-2d", PIN_DHT);
        lcd.setCursor(0, 0);
        lcd.print("ERR: Sensor DHT ");
        lcd.setCursor(0, 1);
        lcd.print(barisErr2);
      } else {
        char baris1[17];
        if (lembab >= 100.0) {
          snprintf(baris1, sizeof(baris1), "T:%4.1fC H:100%%%s", suhu, isMalam ? "ML" : "SG");
        } else {
          snprintf(baris1, sizeof(baris1), "T:%4.1fC H:%2.0f%%%c%s",
                   suhu,
                   lembab,
                   indikatorMQTT,
                   isMalam ? "ML" : "SG");
        }
        lcd.setCursor(0, 0);
        lcd.print(baris1);

        char baris2[17];
        snprintf(baris2, sizeof(baris2), "K:%-3sF:%-3s B:%-3s",
                 statusKipas ? "ON" : "OFF",
                 statusFogger ? "ON" : "OFF",
                 statusBuzzer ? "ON" : "OFF");
        lcd.setCursor(0, 1);
        lcd.print(baris2);
      }
    }

    if (!sensorError) {
      Serial.print("[EMQX:"); Serial.print(mqttTerhubung ? "OK" : "OFF"); Serial.print("] ");
      Serial.print(isMalam ? "MALAM" : "SIANG");
      Serial.print(" | Suhu: "); Serial.print(suhu, 1); Serial.print("°C");
      Serial.print(" | Lembab: "); Serial.print(lembab, 1); Serial.print("%");
      Serial.print(" || KPS: "); Serial.print(statusKipas ? "ON " : "OFF");
      if (overrideKipasAktif) Serial.print("(OV)");
      Serial.print(" | FOG: "); Serial.print(statusTeksFog);
      if (overrideFoggerAktif) Serial.print("(OV)");
      Serial.print(" | ALM: "); Serial.println(statusBuzzer ? "ON" : "OFF");
    }
  }
}