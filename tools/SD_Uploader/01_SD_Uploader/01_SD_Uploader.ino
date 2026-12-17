/* Reliable block-by-block BMP upload over USB Serial. SD CS=53.
   Protocol: READY -> SIZE -> GO -> 512-byte blocks -> K ACK -> DONE. */
#include <SPI.h>
#include <SD.h>
#include <string.h>
#include <stdlib.h>
const uint8_t SD_CS_PIN = 53;
const char TARGET_FILE[] = "BG.BMP";
const uint32_t MAX_FILE_SIZE = 600000UL;
const uint16_t BLOCK_SIZE = 512;

static bool readLine(char *buf, size_t cap, uint32_t timeoutMs) {
  size_t n=0; uint32_t start=millis();
  while (millis()-start < timeoutMs) {
    while (Serial.available()) {
      char c=(char)Serial.read();
      if (c=='\n') { buf[n]='\0'; return true; }
      if (c!='\r' && n<cap-1) buf[n++]=c;
    }
  }
  buf[n]='\0'; return false;
}
void setup() {
  Serial.begin(115200); pinMode(53,OUTPUT); delay(700);
  if (!SD.begin(SD_CS_PIN)) { Serial.println(F("ERROR: SD_INIT_FAIL")); return; }
  Serial.println(F("READY"));
  char line[32];
  if (!readLine(line,sizeof(line),120000UL)) { Serial.println(F("ERROR: SIZE_TIMEOUT")); return; }
  if (strncmp(line,"SIZE ",5)!=0) { Serial.println(F("ERROR: BAD_COMMAND")); return; }
  uint32_t fileSize=strtoul(line+5,NULL,10);
  if (fileSize<54 || fileSize>MAX_FILE_SIZE) { Serial.println(F("ERROR: BAD_FILE_SIZE")); return; }
  SD.remove(TARGET_FILE);
  File out=SD.open(TARGET_FILE,FILE_WRITE);
  if (!out) { Serial.println(F("ERROR: OPEN_FAIL")); return; }
  Serial.println(F("GO"));
  uint8_t buffer[BLOCK_SIZE]; uint32_t remaining=fileSize;
  while (remaining>0) {
    uint16_t wanted=(remaining>BLOCK_SIZE)?BLOCK_SIZE:(uint16_t)remaining;
    uint16_t got=0; uint32_t start=millis();
    while (got<wanted) {
      if (Serial.available()) { int c=Serial.read(); if(c>=0){buffer[got++]=(uint8_t)c;start=millis();} }
      else if(millis()-start>20000UL){out.close();Serial.println(F("ERROR: DATA_TIMEOUT"));return;}
    }
    if(out.write(buffer,wanted)!=wanted){out.close();Serial.println(F("ERROR: WRITE_FAIL"));return;}
    remaining-=wanted;
    Serial.write('K'); // only acknowledge after SD write completes
  }
  out.flush(); out.close();
  File check=SD.open(TARGET_FILE,FILE_READ);
  if(!check){Serial.println(F("ERROR: VERIFY_OPEN_FAIL"));return;}
  uint32_t actualSize=check.size(); int h0=check.read(),h1=check.read(); check.close();
  if(actualSize!=fileSize || h0!='B' || h1!='M'){Serial.println(F("ERROR: VERIFY_FAIL"));return;}
  Serial.print(F("DONE ")); Serial.println(actualSize);
}
void loop() {}
