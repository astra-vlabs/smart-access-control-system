#include <SPI.h>
#include <MFRC522.h>

#define SS_PIN 10
#define RST_PIN 9

#define GREEN_LED 6
#define RED_LED 7

MFRC522 rfid(SS_PIN, RST_PIN);

void setup() {
  Serial.begin(9600);
  SPI.begin();
  rfid.PCD_Init();

  pinMode(GREEN_LED, OUTPUT);
  pinMode(RED_LED, OUTPUT);

  digitalWrite(GREEN_LED, LOW);
  digitalWrite(RED_LED, LOW);

  Serial.println("RC522 RFID Test");
  Serial.println("Place your card near the reader...");
}

void loop() {

  if (!rfid.PICC_IsNewCardPresent()) {
    return;
  }

  if (!rfid.PICC_ReadCardSerial()) {
    return;
  }

  // Print UID
  Serial.print("Card UID: ");

  String uid = "";

  for (byte i = 0; i < rfid.uid.size; i++) {
    if (rfid.uid.uidByte[i] < 0x10) {
      Serial.print("0");
      uid += "0";
    }

    Serial.print(rfid.uid.uidByte[i], HEX);
    uid += String(rfid.uid.uidByte[i], HEX);

    if (i < rfid.uid.size - 1) {
      Serial.print(" ");
      uid += " ";
    }
  }

  Serial.println();

  uid.toUpperCase();

  // Turn both LEDs off first
  digitalWrite(GREEN_LED, LOW);
  digitalWrite(RED_LED, LOW);

  if (uid == "81 6C CF 16") {
    Serial.println("GREEN CARD");
    digitalWrite(GREEN_LED, HIGH);
    delay(2000);
    digitalWrite(GREEN_LED, LOW);
  }
  else if (uid == "13 7D 35 07") {
    Serial.println("RED CARD");
    digitalWrite(RED_LED, HIGH);
    delay(2000);
    digitalWrite(RED_LED, LOW);
  }
  else {
    Serial.println("Unknown Card");
  }

  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
}



// #include <SPI.h>
// #include <MFRC522.h>

// #define SS_PIN 10
// #define RST_PIN 9

// MFRC522 rfid(SS_PIN, RST_PIN);

// void setup() {
//   Serial.begin(9600);
//   SPI.begin();
//   rfid.PCD_Init();

//   Serial.println("RC522 RFID Test");
//   Serial.println("Place your card near the reader...");
// }

// void loop() {
//   // Look for a new card
//   if (!rfid.PICC_IsNewCardPresent()) {
//     return;
//   }

//   // Select the card
//   if (!rfid.PICC_ReadCardSerial()) {
//     return;
//   }

//   Serial.print("Card UID: ");

//   for (byte i = 0; i < rfid.uid.size; i++) {
//     if (rfid.uid.uidByte[i] < 0x10) {
//       Serial.print("0");
//     }
//     Serial.print(rfid.uid.uidByte[i], HEX);
//     Serial.print(" ");
//   }

//   Serial.println();

//   rfid.PICC_HaltA();
//   rfid.PCD_StopCrypto1();
// }