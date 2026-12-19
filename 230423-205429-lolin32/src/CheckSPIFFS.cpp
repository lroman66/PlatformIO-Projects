#include <Arduino.h>
#include "SPIFFS.h"

void setup() {

  Serial.begin(115200);
  Serial.println("System started");

  if(!SPIFFS.begin()){ 
    Serial.println("An Error has occurred while mounting SPIFFS");  
  }

    File root = SPIFFS.open("/");
    File file = root.openNextFile();

    while(file){
          Serial.print("FILE: ");
          Serial.println(file.name());
          file = root.openNextFile();
    }
  
}

void loop() {
  // put your main code here, to run repeatedly:

}
