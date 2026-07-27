#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include <Wire.h>
#include <vector>

#include <MFRC522v2.h>
#include <MFRC522DriverSPI.h>
#include <MFRC522DriverPinSimple.h>

#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#include "AudioFileSourceSD.h"
#include "AudioGeneratorMP3.h"
#include "AudioOutputI2S.h"

#include "ESP_I2S.h"
#include "BluetoothA2DPSink.h"

I2SClass i2s;
BluetoothA2DPSink a2dp_sink(i2s);

#define MODE_SEL_PIN 22

enum DeviceMode
{
  MODE_NFC,
  MODE_BT
};
DeviceMode currentMode;

#define SD_MOSI 13
#define SD_MISO 21
#define SD_SCK 14
#define SD_CS 15

SPIClass hspi(HSPI);

MFRC522DriverPinSimple ss_pin(5);
MFRC522DriverSPI driver{ss_pin};
MFRC522 mfrc522{driver};

#define I2S_BCLK 27
#define I2S_LRC 26
#define I2S_DOUT 25

#define POT_PIN 34

const float POT_SMOOTHING = 0.1f;
const float POT_CHANGE_THRESHOLD = 0.02f;

float potFiltered = 0.0f;
bool potInitialized = false;

#define BTN_PAUSE 33
#define BTN_QUEUE 12

bool lastStatePause = LOW;
bool isPaused = false;

unsigned long lastPauseClickTime = 0;
const unsigned long DOUBLE_CLICK_TIME = 350;
bool clickPending = false;

bool lastStateQueue = LOW;
bool queueModeActive = false;
unsigned long queueModeTargetTime = 0;
const unsigned long QUEUE_TIMEOUT = 5000;

std::vector<String> songQueue;

#define OLED_SDA 16
#define OLED_SCL 17
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET -1
#define OLED_I2C_ADDR 0x3C

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

float volume = 0.3;

AudioGeneratorMP3 *mp3 = nullptr;
AudioFileSourceSD *file = nullptr;
AudioOutputI2S *out = nullptr;

String currentSong = "";

SemaphoreHandle_t stateMutex;

struct DisplayState
{
  String songName;
  bool isPlaying;
  bool isPaused;
  float volume;
  DeviceMode mode;
  bool isQueueMode;
  int queueSize;
};

DisplayState sharedState;
TaskHandle_t displayTaskHandle = nullptr;

void updateSharedState()
{
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(5)) == pdTRUE)
  {
    sharedState.songName = currentSong;
    if (currentMode == MODE_NFC)
    {
      sharedState.isPlaying = (mp3 && mp3->isRunning());
      sharedState.isPaused = isPaused;
    }
    else
    {
      auto state = a2dp_sink.get_audio_state();
      sharedState.isPlaying = (state == ESP_A2D_AUDIO_STATE_STARTED);
      sharedState.isPaused = (state == ESP_A2D_AUDIO_STATE_STOPPED || isPaused);
    }
    sharedState.volume = volume;
    sharedState.mode = currentMode;
    sharedState.isQueueMode = (currentMode == MODE_NFC && queueModeActive);
    sharedState.queueSize = songQueue.size();
    xSemaphoreGive(stateMutex);
  }
}

void displayTask(void *parameter)
{
  DisplayState localState;

  for (;;)
  {
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE)
    {
      localState = sharedState;
      xSemaphoreGive(stateMutex);
    }

    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);

    display.setTextSize(1);
    display.setCursor(0, 0);
    display.print("Patefon [");
    display.print(localState.mode == MODE_NFC ? "NFC" : "BT");
    display.print("]");
    
    if (localState.mode == MODE_NFC && localState.queueSize > 0)
    {
      display.setCursor(95, 0);
      display.print("+");
      display.print(localState.queueSize);
    }
    
    display.drawLine(0, 10, SCREEN_WIDTH - 1, 10, SSD1306_WHITE);

    display.setCursor(0, 18);
    if (localState.isQueueMode)
    {
      display.print("[Adauga in Coada]");
    }
    else if (localState.songName.length() == 0)
    {
      display.print(localState.mode == MODE_NFC ? "Apropie un tag..." : "Asteptare BT...");
    }
    else
    {
      if (localState.isPaused)
      {
        display.print("Pauza:");
      }
      else
      {
        display.print(localState.isPlaying ? "Reda:" : "Oprit:");
      }
      display.setCursor(0, 30);
      String nameToShow = localState.songName;
      const int maxChars = 21;
      if (nameToShow.length() > maxChars)
      {
        nameToShow = nameToShow.substring(0, maxChars - 3) + "...";
      }
      display.print(nameToShow);
    }

    int iconX = SCREEN_WIDTH - 14;
    int iconY = 14;
    bool showPlayIcon = localState.isPlaying && !localState.isPaused;
    if (showPlayIcon)
    {
      display.fillTriangle(iconX, iconY, iconX, iconY + 10, iconX + 10, iconY + 5, SSD1306_WHITE);
    }
    else
    {
      display.fillRect(iconX, iconY, 3, 10, SSD1306_WHITE);
      display.fillRect(iconX + 6, iconY, 3, 10, SSD1306_WHITE);
    }

    int barX = 0;
    int barY = 52;
    int barWidth = SCREEN_WIDTH - 24;
    int barHeight = 8;

    display.drawRect(barX, barY, barWidth, barHeight, SSD1306_WHITE);
    int fillWidth = (int)((barWidth - 2) * localState.volume);
    if (fillWidth > 0)
    {
      display.fillRect(barX + 1, barY + 1, fillWidth, barHeight - 2, SSD1306_WHITE);
    }

    display.setCursor(barX + barWidth + 4, barY);
    display.print((int)(localState.volume * 100));

    display.display();

    vTaskDelay(pdMS_TO_TICKS(200));
  }
}

void setupDisplay()
{
  Wire.end();
  Wire.begin(OLED_SDA, OLED_SCL);
  Wire.setClock(400000);

  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_I2C_ADDR))
  {
    Serial.println("Eroare OLED!");
    return;
  }

  display.clearDisplay();
  display.setCursor(0, 25);
  display.println("Pornire player...");
  display.display();

  stateMutex = xSemaphoreCreateMutex();

  xTaskCreatePinnedToCore(
      displayTask,
      "DisplayTask",
      4096,
      nullptr,
      1,
      &displayTaskHandle,
      0);
}

String readFilenameFromTag()
{
  String filename = "";
  byte buffer[18];
  byte bufferSize;

  for (byte page = 4; page <= 20; page++)
  {
    bufferSize = sizeof(buffer);
    auto status = mfrc522.MIFARE_Read(page, buffer, &bufferSize);

    if (status != MFRC522Constants::StatusCode::STATUS_OK)
    {
      break;
    }

    for (int i = 0; i < 4; i++)
    {
      char c = (char)buffer[i];
      if (c == 0x00 || c == 0xFF)
      {
        filename.trim();
        return filename;
      }
      filename += c;
    }
  }
  filename.trim();
  return filename;
}

void playSong(String songName)
{
  String path = "/" + songName + ".mp3";

  Serial.println();
  Serial.print("Caut fisier: ");
  Serial.println(path);

  if (!SD.exists(path))
  {
    Serial.println("Fisierul nu exista!");
    return;
  }

  if (mp3 && mp3->isRunning())
  {
    mp3->stop();
  }

  if (file)
  {
    delete file;
    file = nullptr;
  }

  file = new AudioFileSourceSD(path.c_str());

  mp3->begin(file, out);
  out->SetGain(volume);

  currentSong = songName;
  isPaused = false;
  updateSharedState();

  Serial.print("Redare pornita la volumul: ");
  Serial.println(volume);
}

void handleVolumePot()
{
  int raw = analogRead(POT_PIN);
  float target = raw / 4095.0f;

  if (!potInitialized)
  {
    potFiltered = target;
    potInitialized = true;
  }
  else
  {
    potFiltered += POT_SMOOTHING * (target - potFiltered);
  }

  if (fabs(potFiltered - volume) > POT_CHANGE_THRESHOLD)
  {
    volume = potFiltered;
    if (currentMode == MODE_NFC)
    {
      out->SetGain(volume);
    }
    else
    {
      a2dp_sink.set_volume((uint8_t)(volume * 127));
    }
    updateSharedState();
  }
}

void executeNfcSkip()
{
  if (!songQueue.empty())
  {
    String nextSong = songQueue.front();
    songQueue.erase(songQueue.begin());
    playSong(nextSong);
    Serial.println("Skip NFC -> Urmatoarea melodie");
  }
  else
  {
    if (mp3 && mp3->isRunning())
    {
      mp3->stop();
    }
    currentSong = "";
    isPaused = false;
    updateSharedState();
    Serial.println("Skip NFC -> Coada este goala, oprit");
  }
}

void executeNfcPauseToggle()
{
  if (mp3 && mp3->isRunning())
  {
    isPaused = !isPaused;
    if (isPaused)
    {
      out->stop();
      Serial.println("Pauza NFC");
    }
    else
    {
      out->begin();
      out->SetGain(volume);
      Serial.println("Redare reluata NFC");
    }
    updateSharedState();
  }
}

void executeBtPauseToggle()
{
  isPaused = !isPaused;
  if (isPaused)
  {
    a2dp_sink.pause();
    Serial.println("Pauza BT");
  }
  else
  {
    a2dp_sink.play();
    Serial.println("Redare reluata BT");
  }
  updateSharedState();
}

void handlePauseButton()
{
  bool currentStatePause = digitalRead(BTN_PAUSE);

  if (currentStatePause == HIGH && lastStatePause == LOW)
  {
    unsigned long clickTime = millis();
    if (clickTime - lastPauseClickTime < DOUBLE_CLICK_TIME)
    {
      clickPending = false;
      if (currentMode == MODE_NFC)
      {
        executeNfcSkip();
      }
      else
      {
        a2dp_sink.next();
        isPaused = false;
        Serial.println("Skip BT");
        updateSharedState();
      }
    }
    else
    {
      clickPending = true;
    }
    lastPauseClickTime = clickTime;
    delay(50);
  }

  lastStatePause = currentStatePause;

  if (clickPending && (millis() - lastPauseClickTime >= DOUBLE_CLICK_TIME))
  {
    clickPending = false;
    if (currentMode == MODE_NFC)
    {
      executeNfcPauseToggle();
    }
    else
    {
      executeBtPauseToggle();
    }
  }
}

void handleQueueButton()
{
  if (currentMode != MODE_NFC) return;

  bool currentStateQueue = digitalRead(BTN_QUEUE);

  if (currentStateQueue == HIGH && lastStateQueue == LOW)
  {
    queueModeActive = true;
    queueModeTargetTime = millis();
    updateSharedState();
    Serial.println("Mod Coada activat. Scaneaza un tag in urmatoarele 5 secunde...");
    delay(50);
  }

  lastStateQueue = currentStateQueue;

  if (queueModeActive && (millis() - queueModeTargetTime >= QUEUE_TIMEOUT))
  {
    queueModeActive = false;
    updateSharedState();
    Serial.println("Mod Coada expirat.");
  }
}

DeviceMode lastRawReading;
unsigned long lastRawChangeTime = 0;
bool rawReadingInitialized = false;
const unsigned long MODE_DEBOUNCE_MS = 300;

void checkModeSwitch()
{
  DeviceMode reading = digitalRead(MODE_SEL_PIN) ? MODE_NFC : MODE_BT;

  if (!rawReadingInitialized)
  {
    lastRawReading = reading;
    rawReadingInitialized = true;
    lastRawChangeTime = millis();
    return;
  }

  if (reading != lastRawReading)
  {
    lastRawReading = reading;
    lastRawChangeTime = millis();
    return;
  }

  if (reading != currentMode && (millis() - lastRawChangeTime) >= MODE_DEBOUNCE_MS)
  {
    Serial.println("Schimbare de mod stabila detectata -> repornesc...");
    delay(100);
    esp_restart();
  }
}

void setupNfcPlayer()
{
  hspi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (!SD.begin(SD_CS, hspi))
  {
    Serial.println("Eroare SD!");
    while (1)
      ;
  }
  Serial.println("SD OK");
  Serial.printf("CPU: %lu MHz\n", getCpuFrequencyMhz());

  SPI.begin();
  mfrc522.PCD_Init();
  Serial.println("RC522 OK");

  out = new AudioOutputI2S();
  out->SetPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);

  potFiltered = volume;
  potInitialized = true;
  out->SetGain(volume);

  mp3 = new AudioGeneratorMP3();
  Serial.println("Apropie un tag...");

  setupDisplay();
  updateSharedState();
}

void metadataCallback(uint8_t id, const uint8_t *payload)
{
  if (id == 0x01 && payload != nullptr)
  {
    currentSong = String((const char *)payload);
    isPaused = false;
    updateSharedState();
  }
}

void setupBluetoothSpeaker()
{
  analogReadResolution(12);
  analogSetPinAttenuation(POT_PIN, ADC_11db);

  int rawStart = analogRead(POT_PIN);
  volume = rawStart / 4095.0f;
  potFiltered = volume;
  potInitialized = true;

  i2s.setPins(I2S_BCLK, I2S_LRC, I2S_DOUT);
  if (!i2s.begin(I2S_MODE_STD, 44100, I2S_DATA_BIT_WIDTH_16BIT,
                 I2S_SLOT_MODE_STEREO, I2S_STD_SLOT_BOTH))
  {
    Serial.println("Eroare initializare I2S!");
    while (1)
      ;
  }

  a2dp_sink.set_avrc_metadata_callback(metadataCallback);
  a2dp_sink.set_volume((uint8_t)(volume * 127));
  a2dp_sink.start("Patefon de buget");

  setupDisplay();
  updateSharedState();
}

void setup()
{
  Serial.begin(115200);
  Serial.println("Pornire...");
  pinMode(BTN_PAUSE, INPUT);
  pinMode(BTN_QUEUE, INPUT);
  pinMode(MODE_SEL_PIN, INPUT);

  currentMode = digitalRead(MODE_SEL_PIN) ? MODE_NFC : MODE_BT;

  pinMode(POT_PIN, INPUT);
  analogReadResolution(12);
  analogRead(POT_PIN);
  analogSetPinAttenuation(POT_PIN, ADC_11db);
  int rawStart = analogRead(POT_PIN);
  volume = rawStart / 4095.0f;

  stateMutex = xSemaphoreCreateMutex();

  if (currentMode == MODE_NFC)
  {
    Serial.println("Mod: NFC Player");
    setupNfcPlayer();
  }
  else
  {
    Serial.println("Mod: Boxa Bluetooth");
    setupBluetoothSpeaker();
  }
}

void loopNfcPlayer()
{
  checkModeSwitch();
  
  if (mp3 && mp3->isRunning() && !isPaused)
  {
    if (!mp3->loop())
    {
      mp3->stop();
      currentSong = "";
      isPaused = false;
      
      if (!songQueue.empty())
      {
        String nextSong = songQueue.front();
        songQueue.erase(songQueue.begin());
        playSong(nextSong);
      }
      else
      {
        updateSharedState();
        Serial.println("Sfarsit melodie - coada este goala");
      }
    }
  }

  handleVolumePot();
  handlePauseButton();
  handleQueueButton();

  if (!mfrc522.PICC_IsNewCardPresent())
  {
    return;
  }

  if (!mfrc522.PICC_ReadCardSerial())
  {
    return;
  }

  String songName = readFilenameFromTag();
  Serial.print("Tag detectat: ");
  Serial.println(songName);

  if (queueModeActive)
  {
    songQueue.push_back(songName);
    Serial.print("Adaugat in coada: ");
    Serial.println(songName);
    queueModeActive = false;
    updateSharedState();
    mfrc522.PICC_HaltA();
    return;
  }

  if (songName == currentSong && mp3 && mp3->isRunning())
  {
    mfrc522.PICC_HaltA();
    return;
  }

  playSong(songName);
  mfrc522.PICC_HaltA();
}

void loopBluetoothSpeaker()
{
  checkModeSwitch();
  handleVolumePot();
  handlePauseButton();
  
  static unsigned long lastStateCheck = 0;
  if (millis() - lastStateCheck > 500)
  {
    lastStateCheck = millis();
    updateSharedState();
  }
}

void loop()
{
  if (currentMode == MODE_NFC)
  {
    loopNfcPlayer();
  }
  else
  {
    loopBluetoothSpeaker();
  }
}