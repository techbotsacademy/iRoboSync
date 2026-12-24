/*## 1. Prerequisites
- ESP32 DevKit (ESP32-WROOM)
- Arduino IDE
- Wi-Fi connection
- Groq API key

Get your API key from [Groq Console](https://console.groq.com/keys).

## 2. ESP32 Arduino Code
Install the **ArduinoJson** library through the Arduino IDE:

`Sketch → Include Library → Manage Libraries → Search ArduinoJson → Install`

The sketch uses Groq's Chat Completions endpoint and the `openai/gpt-oss-20b` model.

```
*/
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>

// WiFi credentials
const char* WIFI_SSID = "ssid";
const char* WIFI_PASSWORD = "password";

// Groq API key
const char* GROQ_API_KEY = "API_KEY";

// Groq API endpoint
const char* GROQ_URL =
  "https://api.groq.com/openai/v1/chat/completions";

// Model verified using CURL
const char* MODEL = "openai/gpt-oss-120b";

String question = "";

void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.println("\nESP32 + GROQ AI");

  // Connect to WiFi
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print("Connecting to WiFi");

  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }

  Serial.println("\nWiFi Connected!");
  Serial.print("IP Address: ");
  Serial.println(WiFi.localIP());

  Serial.println("\nEnter your question:");
}

void loop() {

  while (Serial.available()) {
    char c = Serial.read();

    if (c == '\n' || c == '\r') {

      if (question.length() > 0) {
        askGroq(question);
        question = "";

        Serial.println("\nEnter another question:");
      }

    } else {

      if (question.length() < 500) {
        question += c;
      }
    }
  }
}

void askGroq(String userQuestion) {

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi disconnected!");
    return;
  }

  Serial.println("\nSending question to Groq...");
  Serial.println("Question: " + userQuestion);

  WiFiClientSecure client;

  // For initial testing only.
  // Use certificate validation in production.
  client.setInsecure();

  HTTPClient https;

  https.setTimeout(30000);

  if (!https.begin(client, GROQ_URL)) {
    Serial.println("Unable to connect to Groq");
    return;
  }

  https.addHeader("Content-Type", "application/json");
  https.addHeader(
    "Authorization",
    String("Bearer ") + GROQ_API_KEY
  );

  // Create JSON request
  JsonDocument requestDoc;

  requestDoc["model"] = MODEL;
  requestDoc["max_completion_tokens"] = 512;

  JsonArray messages =
    requestDoc["messages"].to<JsonArray>();

  JsonObject systemMessage =
    messages.add<JsonObject>();

  systemMessage["role"] = "system";
  systemMessage["content"] =
    "You are a helpful AI assistant. "
    "Give clear and concise answers.";

  JsonObject userMessage =
    messages.add<JsonObject>();

  userMessage["role"] = "user";
  userMessage["content"] = userQuestion;

  // Convert JSON to String
  String requestBody;
  serializeJson(requestDoc, requestBody);

  Serial.println("\nRequest JSON:");
  Serial.println(requestBody);

  // Send POST request
  int httpResponseCode = https.POST(requestBody);

  Serial.print("\nHTTP Response Code: ");
  Serial.println(httpResponseCode);

  if (httpResponseCode > 0) {

    String response = https.getString();

    if (httpResponseCode == HTTP_CODE_OK) {

      JsonDocument responseDoc;

      DeserializationError error =
        deserializeJson(responseDoc, response);

      if (error) {

        Serial.print("JSON parsing failed: ");
        Serial.println(error.c_str());

        Serial.println(response);

      } else {

        const char* answer =
          responseDoc["choices"][0]
                     ["message"]["content"];

        Serial.println(
          "\n========== GROQ AI ANSWER =========="
        );

        if (answer != nullptr) {
          Serial.println(answer);
        } else {
          Serial.println("No answer received.");
          Serial.println(response);
        }

        Serial.println(
          "===================================="
        );
      }

    } else {

      Serial.println("\nGroq API Error:");
      Serial.println(response);
    }

  } else {

    Serial.print("HTTP request failed: ");
    Serial.println(
      https.errorToString(httpResponseCode)
    );
  }

  https.end();
}
/*
```

## 3. Upload and Test
1. Replace `YOUR_WIFI_NAME` with your Wi-Fi SSID.
2. Replace `YOUR_WIFI_PASSWORD` with your Wi-Fi password.
3. Replace `YOUR_GROQ_API_KEY` with your Groq API key.
4. Select your ESP32 board and COM port.
5. Upload the sketch.*/
6. Open the Serial Monitor (set to `115200` baud and **Both NL & CR** or **Newline**).
*/
