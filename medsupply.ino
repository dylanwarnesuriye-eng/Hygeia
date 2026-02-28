#include <WiFi.h>
#include <time.h>
#include <esp_now.h>
#include <Firebase_ESP_Client.h>
#include <addons/TokenHelper.h>
#include <Preferences.h>

#define STEP_PIN 19
#define DIR_PIN 18
const int ledPin = 21;
const int msgLedPin = 13;
const int stepsPerRevolution = 20;
const int microsteps = 10; // Assuming 1/10 microstepping
const long totalSteps = (stepsPerRevolution * microsteps) / 12; // Each slot is 30 degrees (360/12). (200 steps / 360 deg) * 30 deg = ~16.67 steps.
const long delayPerStep = 2500;

// WiFi Credentials (Must match the Router, not the Glove AP, for Internet access)
const char* WIFI_SSID = "Dialog 4G 218";
const char* WIFI_PASSWORD = "B4c8f3bD";

// Firebase Configuration
#define API_KEY "AIzaSyBQAWuh6KcJH4IPyBkXvCBJje7PCnAXW0g"
#define USER_EMAIL "dinethmeditha12345@gmail.com"
#define USER_PASSWORD "123456"
#define FIREBASE_PROJECT_ID "hygeia-48aa8"

const char* ntpServer = "pool.ntp.org";
const long gmtOffset_sec = 19800; // GMT+5:30
const int daylightOffset_sec = 0;

// IMPORTANT: Replace this with the actual MAC address from the smart glove's serial monitor
uint8_t receiverMAC[] = {0xAB, 0xCD, 0xEF, 0x12, 0x34, 0x56}; // <--- REPLACE WITH GLOVE MAC
uint8_t senderMAC[6];

bool scheduled[12] = {false};
bool triggered[12] = {false};
bool expired[12] = {false};
int scheduleHours[12] = {-1};   // Store Hour (0-23)
int scheduleMinutes[12] = {-1}; // Store Minute (0-59)
bool runLoopNow = false;
bool isRunning[12] = {false};
bool manualRunning = false;

// Non-blocking stepper/LED control
bool stepperSequenceActive = false;
unsigned long stepperSequenceStart = 0;
const unsigned long ledOnDuration = 3000;

bool msgLedBlink = false;
unsigned long msgLedStart = 0;
const unsigned long msgLedDuration = 2000;

String lastReceivedMessage = ""; //  Store last received ESP-NOW message
String currentScheduleConfig = ""; // Store current config to prevent reset on reconnect

// Firebase Objects
FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;
Preferences preferences;

// Function Prototypes (Forward Declarations)
void startStepperSequence(bool isManual, int scheduleIndex = -1);
void handleStepperSequence();
void uploadStatusToFirestore();

void setup() {
  Serial.begin(115200);

  pinMode(STEP_PIN, OUTPUT);
  pinMode(DIR_PIN, OUTPUT);
  pinMode(ledPin, OUTPUT);
  pinMode(msgLedPin, OUTPUT);
  digitalWrite(DIR_PIN, HIGH);
  digitalWrite(msgLedPin, LOW);

  // Set device as a Wi-Fi Station and Access Point
  WiFi.mode(WIFI_AP_STA);

  // Connect to Internet Router (Required for Firebase)
  // Note: ESP-NOW will work if Glove is also connected to the same Router (same channel)
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nConnected to WiFi!");

  configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);

  // Load saved schedule from Flash memory
  preferences.begin("hygeia", false);
  Serial.println("Loading saved schedule...");
  for (int i = 0; i < 12; i++) {
    char keyH[8], keyM[8], keyT[8];
    sprintf(keyH, "h%d", i);
    sprintf(keyM, "m%d", i);
    sprintf(keyT, "t%d", i);
    
    scheduleHours[i] = preferences.getInt(keyH, -1);
    scheduleMinutes[i] = preferences.getInt(keyM, -1);
    triggered[i] = preferences.getBool(keyT, false); // Load 'Done' status
    
    if (scheduleHours[i] != -1 && scheduleMinutes[i] != -1) {
      scheduled[i] = true;
      Serial.printf("Slot %d loaded: %02d:%02d (Done: %d)\n", i, scheduleHours[i], scheduleMinutes[i], triggered[i]);
      
      // Reconstruct config string to match Firebase format
      if (currentScheduleConfig.length() > 0) currentScheduleConfig += ",";
      char timeBuf[16];
      sprintf(timeBuf, "%d-%02d:%02d", i, scheduleHours[i], scheduleMinutes[i]);
      currentScheduleConfig += String(timeBuf);
    }
  }

  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW init failed");
    return;
  }

  WiFi.macAddress(senderMAC);
  Serial.print("Sender MAC Address: ");
  for (int i = 0; i < 6; i++) {
    if (senderMAC[i] < 16) Serial.print("0");
    Serial.print(senderMAC[i], HEX);
    if (i < 5) Serial.print(":");
  }
  Serial.println();

  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, receiverMAC, 6);
  peerInfo.channel = 0;
  peerInfo.encrypt = false;

  if (esp_now_add_peer(&peerInfo) != ESP_OK) {
    Serial.println("Failed to add ESP-NOW peer");
  }

  esp_now_register_recv_cb(onDataRecv);
  Serial.println("ESP-NOW receive callback registered.");

  // Initialize Firebase
  config.api_key = API_KEY;
  auth.user.email = USER_EMAIL;
  auth.user.password = USER_PASSWORD;
  config.token_status_callback = tokenStatusCallback;
  Firebase.begin(&config, &auth);
  Firebase.reconnectWiFi(true);
}

void loop() {
  checkAndRunSchedule();
  checkFirestoreSchedule(); // Check for updates
  uploadStatusToFirestore(); // Upload status to web

  if (runLoopNow) {
    runLoopNow = false;
    startStepperSequence(true);
  }

  if (msgLedBlink && (millis() - msgLedStart >= msgLedDuration)) {
    digitalWrite(msgLedPin, LOW);
    msgLedBlink = false;
  }

  handleStepperSequence();
}

void checkAndRunSchedule() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) return;

  for (int i = 0; i < 12; i++) {
    if (scheduled[i] && !triggered[i]) {
      // Check if current time matches scheduled time
      if (timeinfo.tm_hour == scheduleHours[i] && timeinfo.tm_min == scheduleMinutes[i]) {
        startStepperSequence(false, i);
        triggered[i] = true;
        // Save 'Done' status to preferences immediately
        char keyT[8]; sprintf(keyT, "t%d", i); preferences.putBool(keyT, true);
        
        Serial.printf("Slot %d triggered at %02d:%02d\n", i, timeinfo.tm_hour, timeinfo.tm_min);
      }
    }
  }
}

void checkFirestoreSchedule() {
  static unsigned long lastCheck = 0;
  if (millis() - lastCheck < 10000) return; // Check every 10 seconds
  lastCheck = millis();

  if (Firebase.ready()) {
    // Path: projects/{project_id}/databases/(default)/documents/hygeia/schedule
    if (Firebase.Firestore.getDocument(&fbdo, FIREBASE_PROJECT_ID, "", "hygeia/schedule")) {
       FirebaseJson json;
       json.setJsonData(fbdo.payload().c_str());
       FirebaseJsonData result;
       
       // We expect a field named 'config' containing the string "0-10,1-120"
       json.get(result, "fields/config/stringValue");
       if (result.success) {
          String param = result.to<String>();
          // Only parse if the config is actually different from what we have
          if (param != currentScheduleConfig) {
             parseScheduleString(param);
          }
       }
       
       // Check for manual trigger
       json.get(result, "fields/manualTrigger/booleanValue");
       if (result.success && result.to<bool>()) {
          runLoopNow = true;
          // Reset trigger in Firestore
          FirebaseJson update;
          update.set("fields/manualTrigger/booleanValue", false);
          Firebase.Firestore.patchDocument(&fbdo, FIREBASE_PROJECT_ID, "", "hygeia/schedule", update.raw(), "manualTrigger");
       }
    }
  }
}

void parseScheduleString(String param) {
    currentScheduleConfig = param; // Update global config
    
    param.trim();
    Serial.println("New Schedule Received: " + param);

    for (int i = 0; i < 12; i++) {
      scheduled[i] = false;
      triggered[i] = false;
      expired[i] = false;
      scheduleHours[i] = -1;
      scheduleMinutes[i] = -1;
      
      // Clear from preferences
      char keyH[8], keyM[8], keyT[8];
      sprintf(keyH, "h%d", i); preferences.putInt(keyH, -1);
      sprintf(keyM, "m%d", i); preferences.putInt(keyM, -1);
      sprintf(keyT, "t%d", i); preferences.putBool(keyT, false);
    }

    while (param.length() > 0) {
      int sep = param.indexOf(',');
      String pair = (sep == -1) ? param : param.substring(0, sep);
      int dash = pair.indexOf('-');
      if (dash > 0) {
        int index = pair.substring(0, dash).toInt();
        String timeStr = pair.substring(dash + 1); // Format "HH:MM"
        int colon = timeStr.indexOf(':');
        
        if (index >= 0 && index < 12 && colon > 0) {
          int h = timeStr.substring(0, colon).toInt();
          int m = timeStr.substring(colon + 1).toInt();
          
          scheduled[index] = true;
          scheduleHours[index] = h;
          scheduleMinutes[index] = m;
          
          // Save to preferences
          char keyH[8], keyM[8], keyT[8];
          sprintf(keyH, "h%d", index); preferences.putInt(keyH, h);
          sprintf(keyM, "m%d", index); preferences.putInt(keyM, m);
          sprintf(keyT, "t%d", index); preferences.putBool(keyT, false);
        }
      }
      if (sep == -1) break;
      param = param.substring(sep + 1);
    }
}

void onDataRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  Serial.print("Received message from: ");
  char macStr[18];
  snprintf(macStr, sizeof(macStr),
           "%02X:%02X:%02X:%02X:%02X:%02X",
           info->src_addr[0], info->src_addr[1], info->src_addr[2],
           info->src_addr[3], info->src_addr[4], info->src_addr[5]);
  Serial.println(macStr);

  Serial.print("Data: ");
  lastReceivedMessage = ""; // Reset
  for (int i = 0; i < len; i++) {
    lastReceivedMessage += (char)data[i]; // Store message
    Serial.print((char)data[i]);
  }
  Serial.println();

  digitalWrite(msgLedPin, HIGH);
  msgLedStart = millis();
  msgLedBlink = true;
}

void startStepperSequence(bool isManual, int scheduleIndex) {
  if (stepperSequenceActive) return; // Prevent re-triggering if already running

  stepperSequenceActive = true;
  stepperSequenceStart = millis();
  manualRunning = isManual;
  if (scheduleIndex != -1) {
    isRunning[scheduleIndex] = true;
  }

  uint8_t msg[] = {1};
  esp_err_t result = esp_now_send(receiverMAC, msg, sizeof(msg));
  if (result == ESP_OK) {
    Serial.println("Vibration signal sent via ESP-NOW.");
  } else {
    Serial.println("Failed to send vibration signal.");
  }  
  
  for (long i = 0; i < totalSteps; i++) {
    digitalWrite(STEP_PIN, HIGH);
    delayMicroseconds(delayPerStep);
    digitalWrite(STEP_PIN, LOW);
    delayMicroseconds(delayPerStep);
  }
  
  digitalWrite(ledPin, HIGH);
}

void handleStepperSequence() {
  if (!stepperSequenceActive) return;

  if (millis() - stepperSequenceStart >= ledOnDuration) {
    digitalWrite(ledPin, LOW);
    stepperSequenceActive = false;
    manualRunning = false;

    // Reset isRunning flags
    for(int i=0; i<12; i++){
      if(isRunning[i]){
        isRunning[i] = false;
      }
    }
    Serial.println("Stepper sequence finished.");
  }
}

void uploadStatusToFirestore() {
  static unsigned long lastUpload = 0;
  if (millis() - lastUpload < 2000) return; // Update every 2 seconds
  lastUpload = millis();

  if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
    FirebaseJson content;
    
    String statusStr = "";
    for (int i = 0; i < 12; i++) {
      if (i > 0) statusStr += ",";
      if (isRunning[i]) statusStr += "Running";
      else if (triggered[i]) statusStr += "Done";
      else if (expired[i]) statusStr += "Expired";
      else if (scheduled[i]) statusStr += "Scheduled";
      else statusStr += "None";
    }
    
    // Add Timestamp for Online/Offline check (Convert to UTC)
    time_t now;
    time(&now);
    
    // Only send timestamp if time is valid (greater than year 2020)
    // Also handle UTC conversion safely
    unsigned long timestamp = (unsigned long)now;
    if (timestamp < 1600000000) timestamp = 0; // Ensure valid timestamp
    content.set("fields/timestamp/integerValue", timestamp);

    // Send formatted device time for the clock display
    struct tm timeinfo;
    char timeString[10] = "--:--:--";
    if (getLocalTime(&timeinfo)) {
        strftime(timeString, sizeof(timeString), "%H:%M:%S", &timeinfo);
    }
    content.set("fields/deviceTime/stringValue", timeString);

    content.set("fields/slotStatus/stringValue", statusStr);

    // Path: projects/{project_id}/databases/(default)/documents/hygeia/dispenser
    Firebase.Firestore.patchDocument(&fbdo, FIREBASE_PROJECT_ID, "", "hygeia/dispenser", content.raw(), "slotStatus,deviceTime,timestamp");
  }
}
