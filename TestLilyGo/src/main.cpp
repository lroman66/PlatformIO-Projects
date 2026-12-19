#include <Arduino.h>

int i = 0;

void setup() {
  // put your setup code here, to run once:
}

void loop() {
  // put your main code here, to run repeatedly:
  delay(1000);
  Serial.begin(9600);
  Serial.print("Contor ");
  Serial.println(i++);
}