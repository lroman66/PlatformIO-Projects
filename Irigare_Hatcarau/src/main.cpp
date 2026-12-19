/*********
  Rui Santos
  Complete project details at https://randomnerdtutorials.com  
*********/
#include "RTClib.h"
#include <SPI.h>
#include "FS.h"
#include <SD.h>
#include <WiFi.h>
#include <LiquidCrystal_I2C.h>

#define LOW_LEVEL_RELAY

#ifndef test
#define RELAY_ON    LOW
#define RELAY_OFF   HIGH
#else
#define RELAY_ON    HIGH
#define RELAY_OFF   LOW
#endif

#define WaterON     X
#define WaterOFF    _


static bool o_data = false;

LiquidCrystal_I2C lcd(0x27,20,4);

char          timeChar[100];
char          dateChar[50];
String        dateString;
const char    compile_date[] = __DATE__ " " __TIME__; // Data si ora compilarii sketch-ului
const char*   ssid     = "Telekom-520270";
const char*   password = "URZ6h2fDjEtNk";
String        header; // Variable to store the HTTP request
// Auxiliar variables to store the current output state
String        output26State = "off";
String        output27State = "off";
// Assign output variables to GPIO pins
const int     output26 = 26;
const int     output27 = 27;

String          daysOfTheWeek[7] = {"Duminica", "Luni", "Marti", "Miercuri", "Joi", "Vineri", "Sambata"};

//================================================================================================================
String  slogFile="/logfile.txt";
String  sSetari="/setari.txt";
//================================================================================================================


#define       Nr_Relee      16
#define       Header_Lines  11
const String  Head_Settings[11]={ "CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC", 
                                  "CC [01-08]                      Numar Canal",
                                  "CC [00-35]                      Numar PIN Arduino care comanda Canalul ",
                                  "CC [A]ctiv / [I]nactiv          Definitie Canal",
                                  "CC [20X]                        DescriereCanal. Maxim 20 caractere",
                                  "CC [01-04]                      Periodicitate, 1,2,3 ori pe zi",
                                  "CC [00-24]                      Ora Pornire",
                                  "CC [00-59]                      Minut Pornire",
                                  "CC [00-90]                      Numar minute functionare canal",
                                  "CC X_X_X_X                      Zile Udare (X-activa, _-inactiva)",
                                  "CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC"};
// Set web server port number to 80

WiFiServer    server(80);
RTC_DS3231    rtc;
File          Setari;
File          logFile;
IPAddress     adrSistem;


struct        Cel_Prog
{
   int            Nr_Releu = 0;           // Numar Releu [01-08]
   int            GPIO_NO_Canal = 99;      // Numar PIN Arduino care comanda Releul 00-35
   char           Definit_Canal;      // [A]ctiv sau [I]nactiv
   String         DescriereCanal="";     // Max 20 caractere alfanumerice
   int            Periodicitate = 0;
   int            StartOra = 0;           // 00-24
   int            StartMin = 0;           // 00-59
   int            DurataMin = 0;          // 00 - 90
   String         Zile_Udare="_______";         // Zile Udare X=ON _=OFF
   DateTime       StartUdare[6];
   DateTime       StopUdare[6];
   bool           Deschis=false;
};


typedef struct Cel_Prog Prog;

struct  Releu
{
  Prog            Parametrii;
  char            Stare_Releu='N';  // [S]etat sau [N]esetat
};

typedef struct Releu  Releu_Lucru;

Releu_Lucru  Programare[Nr_Relee];

DateTime now;
DateTime future;



String  TimeStamp()
{
DateTime  tmpStamp;
String    tmpDate="";
        tmpStamp = rtc.now();

        tmpDate += DateToString(tmpStamp);
        tmpDate += " --> ";
        return tmpDate;
}        



void setup() 
{
char        c;
char        rawRec[28]={0};
String      Descriere="", Zile="", Raspuns="", s, sSistem, tmpSir;
int         i, urmZi;
uint8_t     cardType;
uint64_t    cardSize;
char        buff[100]={0};
DateTime    xDate;
String      dUdare[8]={"XXXXXXX",
                    "__X_XXX",
                    "__X_X__",
                    "__X_X_X",
                    "XXXXXXX",
                    "XXXXXXX",
                    "XXXXXXX",
                    "XXXXXXX"};



//      Setez fortat la INPUT_PULLUP toti PINII care pot comanda relee pentru a evita bascularea aleatoare a lor pana in momentul in care sunt definiti si setati in codul Handler-ului de Irigare
//=====================================================================================================================================================================================
        pinMode(13,INPUT_PULLUP);
        pinMode(33,INPUT_PULLUP);
        pinMode(32,INPUT_PULLUP);
        pinMode(17,INPUT_PULLUP);
        pinMode(16,INPUT_PULLUP);
        pinMode(00,INPUT_PULLUP);
        pinMode(02,INPUT_PULLUP);
        pinMode(15,INPUT_PULLUP);

//=====================================================================================================================================================================================

/*        digitalWrite(13,RELAY_OFF);
        digitalWrite(33,RELAY_OFF);
        digitalWrite(32,RELAY_OFF);
        digitalWrite(17,RELAY_OFF);
        digitalWrite(16,RELAY_OFF);
        digitalWrite(00,RELAY_OFF);
        digitalWrite(02,RELAY_OFF);
        digitalWrite(15,RELAY_OFF);
*/
        Serial.begin(115200);
        delay(3000);

  
        
        if (! rtc.begin()) {
            Serial.println("Couldn't find RTC");
            while (1);
        }

//        xDate = rtc.now();
//        String xxx = xDate.toString("Astazi este DD/MM/YYYY ora HH:MM");
//        Serial.println(xxx);
/*        for(i=0;i<8;i++)
        {
          dUdare[i].toCharArray(buff, dUdare[i].length()+1);
          Serial.print(buff);
          Serial.printf(" Urmatoarea zi de udare este peste %02d zile\n", NextWaterDayOffset(xDate, dUdare[i]));
        }
        while(1);
*/        
        pinMode(4, OUTPUT);   // Pregatire PIN 4 (care comanda cardul SD)
        
        
        if(!SD.begin(5)) // ATENTIE!!! Pentru SPARKFUN MICRO SD begin(5) in timp ce pentru cel clasic este begin(4). Trebuie aliniate pe ambele platforme pentru a nu mai schimba codul in functie de platforma
        {
            Serial.println("Montarea cititorului de card a esuat");
            while(1);
        }
        cardType = SD.cardType();


        
        if(cardType == CARD_NONE)
        {
            Serial. println("No exista card in cititor");
            while(1);
        }
        Serial.print("Tip SD Card: ");
        if(cardType == CARD_MMC){
            Serial.println("MMC");
        } else if(cardType == CARD_SD){
            Serial.println("SDSC");
        } else if(cardType == CARD_SDHC){
            Serial.println("SDHC");
        } else {
            Serial.println("Necunoscut");
        }
        
        cardSize = SD.cardSize() / (1024 * 1024);
        Serial.printf("SD Card Size: %lluMB\n", cardSize);

       
        logFile = SD.open(slogFile, FILE_APPEND);
        if(!logFile){
            Serial.printf("Eroare deschidere %s", slogFile);
            while(1);
        }
        logFile.close();
        
//      Logheaza data si ora pornirii sistemului        
        DateTime  dataStart;
        dataStart = rtc.now();
        s = DateToString(dataStart);
        sSistem = s + " --> SISTEMUL A PORNIT !";
        AppendtoLog(sSistem);

        // Initialize the output variables as outputs
//        pinMode(output26, OUTPUT);
//        pinMode(output27, OUTPUT);
        // Set outputs to LOW
//        digitalWrite(output26, LOW);
//        digitalWrite(output27, LOW);

//        Serial.print(buff);



//      Incarca setari de pe SD card
        sSetari.toCharArray(buff,sSetari.length()+1);
        Raspuns = SettingsUpload(SD, buff);
        
        if(Raspuns != "OK")
        {
            Serial.print("EROARE: ");
            s = "EROARE: " + Raspuns;
            AppendtoLog(s);
            Serial.println(Raspuns);
            while(1);
        }
        Serial.println("Afisare parametrii incarcati");
        AppendtoLog("Afisare parametrii incarcati");

        for(i=0;i<Nr_Relee;i++)
        {
          if(Programare[i].Parametrii.Nr_Releu != 0)
          {
              Serial.print(Programare[i].Parametrii.Nr_Releu);
              Serial.print(", ");
              Serial.print(Programare[i].Parametrii.GPIO_NO_Canal);
              Serial.print(", ");
              Serial.print(Programare[i].Parametrii.Definit_Canal);
              Serial.print(", ");
              Serial.print(Programare[i].Parametrii.DescriereCanal);
              Serial.print(", ");
              Serial.print(Programare[i].Parametrii.Periodicitate);
              Serial.print(", ");
              Serial.print(Programare[i].Parametrii.StartOra);
              Serial.print(", ");
              Serial.print(Programare[i].Parametrii.StartMin);
              Serial.print(", ");
              Serial.print(Programare[i].Parametrii.DurataMin);
              Serial.print(", ");
              Serial.println(Programare[i].Parametrii.Zile_Udare);
              Serial.flush();
              s = Programare[i].Parametrii.Nr_Releu;
              s += ", ";
              s += Programare[i].Parametrii.GPIO_NO_Canal;
              s += ", ";
              s += Programare[i].Parametrii.Definit_Canal;
              s += ", ";
              s += Programare[i].Parametrii.DescriereCanal;
              s += ", ";
              s += Programare[i].Parametrii.Periodicitate;
              s += ", ";
              s += Programare[i].Parametrii.StartOra;
              s += ", ";
              s += Programare[i].Parametrii.StartMin;
              s += ", ";
              s += Programare[i].Parametrii.DurataMin;
              s += ", ";
              s += Programare[i].Parametrii.Zile_Udare;
              AppendtoLog( s);              

          }

        }
        Serial.println();
        Serial.println();
        AppendtoLog("\n\n");
//        logFile.println();
//        logFile.println();
//================================================================================
//        Salveaza parametrii incarcati in memorie pe SD card
/*        sSetari.toCharArray(buff,sSetari.length()+1);

        Raspuns = SettingsSave(SD, buff);
        if(Raspuns != "OK")
        {
          s = "Eroare la salvare: " + Raspuns;
          Serial.print(s);
          AppendtoLog(s);
        }
        else
        {
          s = "Salvare: " + Raspuns;
          Serial.print(s);
          AppendtoLog(s);
        }
*/

 //================================================================================

/*
        String  tempSir, tempSir1;
        tempSir = "Azi este ";
        DateTime tmpData=rtc.now();
        tempSir += daysOfTheWeek[tmpData.dayOfTheWeek()];


        tempSir1 += "Nxt wat in ";
        tempSir1 += NextWaterDayOffset(tmpData, "XXX___X");
        tempSir1 += " days";
*/        

 //================================================================================

        // Connect to Wi-Fi network with SSID and password
        Serial.print("Connecting to ");
        Serial.println(ssid);
        AppendtoLog("Connecting to ");
        s = ssid;
        AppendtoLog(s);

        WiFi.begin(ssid, password);
        while (WiFi.status() != WL_CONNECTED) 
        {
          delay(500);
          Serial.print(".");
        }

        server.begin();
 //================================================================================

        // Print local IP address and start web server
        Serial.println();
        Serial.println("WiFi connected.");
        Serial.println("IP address: ");
        Serial.println(WiFi.localIP());

 //================================================================================
        
        // Logheaza adresa de IP a serverului Web pornit
        AppendtoLog("WiFi connected!");
        AppendtoLog("IP address: ");
        adrSistem = WiFi.localIP();
        s = IpAddress2String(adrSistem);
        AppendtoLog(s);

 //================================================================================

        // Afiseaza data si ora pornirii sistemului
        xDate = rtc.now();
        tmpSir= DateToString(xDate);
        lcd.begin(20,4);
        lcd.init();
        lcd.backlight();
        lcd.clear();
        lcd.print(tmpSir);
        lcd.setCursor(0,1);
        lcd.print("Sistem PORNIT!");
}


void loop()
{
String      tmpSir;
DateTime    dataoraCurenta;
const char pagina[] PROGMEM = R"rawliteral(
<body><h1>ESP32 Web Server</h1>
%TIMP%
<form>
  <label for="fname">First name:</label>
  <input type="text" id="fname" name="fname"><br><br>
  <label for="lname">Last name:</label>
  <input type="text" id="lname" name="lname" value="11:55"><br><br>
  <input type="submit" value="Trimite">
</form>
</body></html>

)rawliteral";

        handlerIrigare();
        delay(1000);
        dataoraCurenta = rtc.now();
        tmpSir=DateToString(dataoraCurenta);
        lcd.setCursor(0,2);
        lcd.print("====================");
        lcd.setCursor(0,3);
        lcd.print(tmpSir);

        WiFiClient client = server.available();   // Listen for incoming clients
          if (client) {                             // If a new client connects,
            Serial.println("New Client.");          // print a message out in the serial port
            String currentLine = "";                // make a String to hold incoming data from the client
            while (client.connected()) {            // loop while the client's connected
              if (client.available()) {             // if there's bytes to read from the client,
                char c = client.read();             // read a byte, then
                Serial.write(c);                    // print it out the serial monitor
                header += c;
                if (c == '\n') {                    // if the byte is a newline character
                  // if the current line is blank, you got two newline characters in a row.
                  // that's the end of the client HTTP request, so send a response:
                  if (currentLine.length() == 0) {
                    // HTTP headers always start with a response code (e.g. HTTP/1.1 200 OK)
                    // and a content-type so the client knows what's coming, then a blank line:
                    client.println("HTTP/1.1 200 OK");
                    client.println("Content-type:text/html");
                    client.println("Connection: close");
                    client.println();
                    
                    // turns the GPIOs on and off
                    if (header.indexOf("GET /26/on") >= 0) {
                      Serial.println("GPIO 26 on");
                      output26State = "on";
                      digitalWrite(output26, HIGH);
                    } else if (header.indexOf("GET /26/off") >= 0) {
                      Serial.println("GPIO 26 off");
                      output26State = "off";
                      digitalWrite(output26, LOW);
                    } else if (header.indexOf("GET /27/on") >= 0) {
                      Serial.println("GPIO 27 on");
                      output27State = "on";
                      digitalWrite(output27, HIGH);
                    } else if (header.indexOf("GET /27/off") >= 0) {
                      Serial.println("GPIO 27 off");
                      output27State = "off";
                      digitalWrite(output27, LOW);
                    }
                    
                    // Display the HTML web page
                    client.println("<!DOCTYPE html><html>");
                    client.println("<head><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">");
                    client.println("<link rel=\"icon\" href=\"data:,\">");
                    // CSS to style the on/off buttons 
                    // Feel free to change the background-color and font-size attributes to fit your preferences
                    client.println("<style>html { font-family: Helvetica; display: inline-block; margin: 0px auto; text-align: center;}");
                    client.println(".button { background-color: #4CAF50; border: none; color: white; padding: 16px 40px;");
                    client.println("text-decoration: none; font-size: 30px; margin: 2px; cursor: pointer;}");
                    client.println(".button2 {background-color: #555555;}</style></head>");


//                    ==============================================================================================================================
                    // Web Page Heading
        /*            client.println("<body><h1>ESP32 Web Server</h1>");
                    
                    // Display current state, and ON/OFF buttons for GPIO 26  
                    client.println("<p>GPIO 26 - State " + output26State + "</p>");
                    // If the output26State is off, it displays the ON button       
                    if (output26State=="off") {
                      client.println("<p><a href=\"/26/on\"><button class=\"button\">ON</button></a></p>");
                    } else {
                      client.println("<p><a href=\"/26/off\"><button class=\"button button2\">OFF</button></a></p>");
                    } 
                       
                    // Display current state, and ON/OFF buttons for GPIO 27  
                    client.println("<p>GPIO 27 - State " + output27State + "</p>");
                    // If the output27State is off, it displays the ON button       
                    if (output27State=="off") {
                      client.println("<p><a href=\"/27/on\"><button class=\"button\">ON</button></a></p>");
                    } else {
                      client.println("<p><a href=\"/27/off\"><button class=\"button button2\">OFF</button></a></p>");
                    }
        */            
                  
                      client.println(pagina);          
        //            client.println("</body></html>");
                    
                    // The HTTP response ends with another blank line
        //            client.println();
                    // Break out of the while loop
                    break;
                  } else { // if you got a newline, then clear currentLine
                    currentLine = "";
                  }
                } else if (c != '\r') {  // if you got anything else but a carriage return character,
                  currentLine += c;      // add it to the end of the currentLine
                }
              }
            }
            // Clear the header variable
            header = "";
            // Close the connection
            client.stop();
            Serial.println("Client disconnected.");
            Serial.println("");
          }

//                    ==============================================================================================================================
        
}
// ============== END LOOP ==============================



void readFile(fs::FS &fs, const char * path){
    Serial.printf("Reading file: %s\n", path);

    File file = fs.open(path);
    if(!file){
        Serial.println("Eroare la deschidere fisier pentru citire");
        return;
    }

    Serial.print("Citesc din fisier: ");
    while(file.available()){
        Serial.println(file.read());
    }
    file.close();
}

void writeFile(fs::FS &fs, const char * path, const char * message){
    Serial.printf("Writing file: %s\n", path);

    File file = fs.open(path, FILE_WRITE);
    if(!file){
        Serial.println("Eroare la deschidere fisier pentru scriere");
        return;
    }
    if(file.print(message)){
        Serial.println("Scriere efectuata");
    } else {
        Serial.println("Scrierea a esuat");
    }
    file.close();
}

void appendFile(fs::FS &fs, const char * path, const char * message){
    Serial.printf("Appending to file: %s\n", path);

    File file = fs.open(path, FILE_APPEND);
    if(!file){
        Serial.println("Failed to open file for appending");
        return;
    }
    if(file.print(message)){
        Serial.println("Message appended");
    } else {
        Serial.println("Append failed");
    }
    file.close();
}

void renameFile(fs::FS &fs, const char * path1, const char * path2){
    Serial.printf("Renaming file %s to %s\n", path1, path2);
    if (fs.rename(path1, path2)) {
        Serial.println("File renamed");
    } else {
        Serial.println("Rename failed");
    }
}

String deleteFile(fs::FS &fs, const char * path){
    Serial.printf("Deleting file: %s\n", path);
    if(fs.remove(path))
        return "OK";
    else
        return "Stergerea fisierului a esuat";
}

String dateTimeToString(DateTime &dt)
{
    char buffer[50];

    sprintf(buffer, "%d/%d/%d %02d:%02d:%02d",
        dt.day(), dt.month(), dt.year(),
        dt.hour(), dt.minute(), dt.second());

    return String(buffer);
}


String  readLine(File file)
{
String  tempLine="";
char  c;
      while(file.available())
      {
          c=file.read();
          if(c==13)
          {
            c=file.read();
            if(c==10)
            {
              return tempLine;
            }
            else
            {
              if(!file.available())
              {
                return tempLine;
              }              
              tempLine += c;
             }
          }
          else
            tempLine +=c;
      }
}


String SettingsUpload(fs::FS &fs, const char *fis)
{
uint8_t     cardType;
uint64_t    cardSize;
File        fisSetari;
String      settingsLine="";
int         linesCnt=0, i;
//==================================================================================
int         Nr_Releu;                   // Numar Releu [01-08]
int         GPIO_NO_Canal;              // Numar PIN Arduino care comanda Releul 00-35
char        Definit_Canal;              // [A]ctiv sau [I]nactiv
char        DescriereCanal[21]={0};             // Max 20 caractere alfanumerice
int         Periodicitate;
int         StartOra;                   // 00-24
int         StartMin;                   // 00-59
int         DurataMin;                  // 00 - 90
char        Zile_Udare[8]={0};                 // Zile Udare X=ON _=OFF
//==================================================================================
char        buff[100]={0};
        
//        logFile = SD.open(slogFile, FILE_APPEND);

        Serial.println("Se deschide fisierul de setari");
        AppendtoLog("Se deschide fisierul de setari");
        
        fisSetari = fs.open(fis);

        if(!fisSetari)
            return "Eroare deschidere fisier setari!";
        else
        {
            for( i=0; i < Header_Lines ; i++)
            {
                if(!fisSetari.available())
                  break;
                settingsLine = readLine(fisSetari);
                if( Head_Settings[i] != settingsLine )
                {
                  Serial.print(Head_Settings[i]);
                  Serial.print(" -- ");
                  Serial.println(settingsLine);

                  AppendtoLog(Head_Settings[i]+" -- "+settingsLine);

/*                  logFile.print(Head_Settings[i]);
                  logFile.print(" -- ");
                  logFile.println(settingsLine);
*/
                  return "Header fisier necunoscut!";
                }
            }
            if( i != Header_Lines)
              return "Numar linii header fisier incorect";

            linesCnt=0;
            String tmpStr;
//            logFile = SD.open(slogFile, FILE_APPEND);
            AppendtoLog("Se incarca setarile");
            while(fisSetari.available())
            {
                  settingsLine = readLine(fisSetari);

                  settingsLine.toCharArray(buff,settingsLine.length()+1);
                  sscanf(buff,"%2d%2d%c%20c%1d%2d%2d%2d%7c",&Nr_Releu, &GPIO_NO_Canal, &Definit_Canal, DescriereCanal, &Periodicitate, &StartOra, &StartMin, &DurataMin, Zile_Udare);
                  tmpStr = buff;
                  AppendtoLog(tmpStr);
                  
                  Programare[Nr_Releu-1].Parametrii.Nr_Releu = Nr_Releu;
                  Programare[Nr_Releu-1].Parametrii.GPIO_NO_Canal = GPIO_NO_Canal;
                  Programare[Nr_Releu-1].Parametrii.Definit_Canal = Definit_Canal;
                  Programare[Nr_Releu-1].Parametrii.DescriereCanal = DescriereCanal;
                  Programare[Nr_Releu-1].Parametrii.Periodicitate = Periodicitate;
                  Programare[Nr_Releu-1].Parametrii.StartOra = StartOra;
                  Programare[Nr_Releu-1].Parametrii.StartMin = StartMin;
                  Programare[Nr_Releu-1].Parametrii.DurataMin = DurataMin;
                  Programare[Nr_Releu-1].Parametrii.Zile_Udare = Zile_Udare;

                  linesCnt++;
            }
//            logFile.close();
            fisSetari.close();
            if(linesCnt==0)
              return "Lipsa parametri fisier setari";
            else
              return "OK";
        }
}


String SettingsSave(fs::FS &fs, const char *path)
{
int     i;
String  rasp;
char    buff[50]={0};
char    DescriereCanal[21]={0};
char    Zile_Udare[8]={0};
String  rawRec="";
            rasp = deleteFile(fs, path);
            if(rasp != "OK")
              return  rasp;

            Serial.printf("Incepe salvarea parametrilor in fisierul: %s\n", path);
            File file = fs.open(path, FILE_WRITE);
            if(!file)
                return "Eroare la deschidere fisier pentru scriere";
            for(i=0; i < Header_Lines ; i++)
              if( !file.println(Head_Settings[i]) )
                  return "Nu s-a putut scrie header-ul in fisierul de setari";

//            logFile = SD.open(slogFile, FILE_APPEND);
            AppendtoLog("Se incepe salvarea setarilor");
            for(i=0; i < Nr_Relee ; i++)
            {
                if( (Programare[i].Parametrii.Nr_Releu >= 1) && (Programare[i].Parametrii.Nr_Releu <= Nr_Relee) )
                {
                    rawRec="";

                    if(Programare[i].Parametrii.Nr_Releu == 6)
                      Programare[i].Parametrii.DescriereCanal= "Apa catelusi        ";

                    sprintf(buff,"%02d%02d", 
                    Programare[i].Parametrii.Nr_Releu,
                    Programare[i].Parametrii.GPIO_NO_Canal);
                    buff[4]=0;
                    rawRec += buff;
                    rawRec += Programare[i].Parametrii.Definit_Canal;
                    rawRec += Programare[i].Parametrii.DescriereCanal;

                    sprintf(buff,"%1d%02d%02d%02d", 
                    Programare[i].Parametrii.Periodicitate,
                    Programare[i].Parametrii.StartOra,
                    Programare[i].Parametrii.StartMin,
                    Programare[i].Parametrii.DurataMin);
                    buff[7]=0;
                    rawRec += buff;
                    rawRec += Programare[i].Parametrii.Zile_Udare;
                    AppendtoLog(rawRec);
                    Serial.println(rawRec);
                    file.println(rawRec);
                }
             }
//            logFile.close();
            file.close();
            return "OK";
}

void handlerIrigare()
{
  int   i, j, k, l, m;
  int   acumOra;
  int   acumMin;
  DateTime tmpDate, tmpDate1, acum, esteIrigare, oraAcum, oraesteIrigare, acumNext, ON_Udare, OFF_Udare;
  char    charDate[40]={0}, charDate1[40]={0};
  String  tmpStr, sirLog, sirDate, sirDate1, sirON, sirOFF, sirLogare;
  char    *tmpsir, buff[100];
  int       mapDays[7]={6,0,1,2,3,4,5}, indexZiCurenta=0;

  tmpDate = rtc.now();
  acum = DateTime(tmpDate.year(), tmpDate.month(), tmpDate.day(), tmpDate.hour(), tmpDate.minute(),0); // Setare valoare fixa (nr. secunde=0) variabila "acum" pentru comparatii ulterioare
  indexZiCurenta= mapDays[acum.dayOfTheWeek()];
  for(i=0; i < Nr_Relee ; i++)
  {
        if( Programare[i].Parametrii.Nr_Releu > 0 )
        {
                if( Programare[i].Stare_Releu == 'N') // Daca Releul inca nu este setat ...
                {
                      pinMode(Programare[i].Parametrii.GPIO_NO_Canal, OUTPUT);   // Pregatire PIN Rele pentru OUTPUT si setarea lor pe OFF
                      digitalWrite(Programare[i].Parametrii.GPIO_NO_Canal, RELAY_OFF);

                      esteIrigare = DateTime(acum.year(),acum.month(),acum.day(), Programare[i].Parametrii.StartOra, Programare[i].Parametrii.StartMin, 0);
                      if( acum == esteIrigare) // Daca data si ora sunt egale cu cele ale primei irigari ...
                      {
                            if( (Programare[i].Parametrii.Definit_Canal == 'A') && (Programare[i].Parametrii.Zile_Udare.charAt(indexZiCurenta) == 'X') )
                            {
                                    Serial.printf(" IndexZiCurenta %d == Releu %d cu GPIO# %d DESCHIS\n", indexZiCurenta, Programare[i].Parametrii.Nr_Releu, Programare[i].Parametrii.GPIO_NO_Canal);
                                    sprintf(buff, " IndexZiCurenta %d  == Releu %d cu GPIO# %d DESCHIS", Programare[i].Parametrii.Nr_Releu, Programare[i].Parametrii.GPIO_NO_Canal);
                                    digitalWrite(Programare[i].Parametrii.GPIO_NO_Canal, RELAY_ON); // Comanda DESCHIDERE RELEU

//                                    lcd.clear();
                                    sirLogare = DateToString(tmpDate);
                                    lcd.setCursor(0,0);
                                    lcd.print(sirLogare);
                                    lcd.setCursor(0,1);
                                    lcd.printf("RELEU %02d -> ON", Programare[i].Parametrii.Nr_Releu);

                                    Programare[i].Parametrii.Deschis = true;
                                    // Logheaza DESCHIDERE RELEU
                                    sirLog="";
                                    sirLog += buff;
//                                    logFile = SD.open(slogFile, FILE_APPEND);
                                    AppendtoLog(sirLog);
//                                    logFile.close();
                            }
                      }
                      // Seteaza Data si Ora:Min DESCHIDERII si INCHIDERII Releului [i]
                      acumNext = acum;
                      if( esteIrigare < acum)
                          acumNext = acum + TimeSpan(NextWaterDayOffset(acum, Programare[i].Parametrii.Zile_Udare),0,0,0);
                      for( j=0 ; j < Programare[i].Parametrii.Periodicitate ; j++ )
                      {
                            Programare[i].Parametrii.StartUdare[j] = DateTime(acumNext.year(),acumNext.month(),acumNext.day(), Programare[i].Parametrii.StartOra, Programare[i].Parametrii.StartMin, 0)+ TimeSpan(0,j*(24/Programare[i].Parametrii.Periodicitate),0,0);
                            Programare[i].Parametrii.StopUdare[j] = DateTime(acumNext.year(),acumNext.month(),acumNext.day(), Programare[i].Parametrii.StartOra, Programare[i].Parametrii.StartMin, 0) + TimeSpan(0,j*(24/Programare[i].Parametrii.Periodicitate),Programare[i].Parametrii.DurataMin,0);
                            Serial.printf("Start-End Releu%d Set udare %d\n", Programare[i].Parametrii.Nr_Releu, j);
                            DispStEndWater(Programare[i].Parametrii.Nr_Releu, Programare[i].Parametrii.StartUdare[j], Programare[i].Parametrii.StopUdare[j]);
                      }
                      Programare[i].Stare_Releu = 'S';

                      Serial.println("Rezultat programare relee");
                      Serial.println("=========================");
                      for(l=0;l<Nr_Relee;l++)
                      {
                        for(m=0;m<Programare[l].Parametrii.Periodicitate;m++)
                        {
                          tmpDate = Programare[l].Parametrii.StartUdare[m];
                          tmpDate1 = Programare[l].Parametrii.StopUdare[m];
                          sirDate = DateToString(tmpDate);
                          sirDate1 = DateToString(tmpDate1);
                          sirDate.toCharArray(charDate, sirDate.length()+1);
                          sirDate1.toCharArray(charDate1, sirDate1.length()+1);
                          Serial.printf("Releu #%d : %s -- %s\n", Programare[l].Parametrii.Nr_Releu, charDate, charDate1);
                          Serial.println("--------------------------------------------------");
                        }
                      }
                      Serial.println("=========================");

                
                }
                else
                {
                      tmpDate = rtc.now();
                      acum = DateTime(tmpDate.year(), tmpDate.month(), tmpDate.day(), tmpDate.hour(), tmpDate.minute(),0); // Setare valoare fixa (nr. secunde=0) variabila "acum" pentru comparatii ulterioare
                      for( j=0 ; j < Programare[i].Parametrii.Periodicitate; j++ )
                      {
                        if( Programare[i].Parametrii.StartUdare[j] == acum )
                        {
                            if(!Programare[i].Parametrii.Deschis && (Programare[i].Parametrii.Definit_Canal == 'A'))
                            {
//                              logFile = SD.open(slogFile, FILE_APPEND);
                              Serial.printf("Releu %d cu GPIO# %d DESCHIS\n", Programare[i].Parametrii.Nr_Releu, Programare[i].Parametrii.GPIO_NO_Canal);
                              sprintf(buff, " Releu %d cu GPIO# %d DESCHIS", Programare[i].Parametrii.Nr_Releu, Programare[i].Parametrii.GPIO_NO_Canal);
                              digitalWrite(Programare[i].Parametrii.GPIO_NO_Canal, RELAY_ON);

//                              lcd.clear();
                              sirLogare = DateToString(tmpDate);
                              lcd.setCursor(0,0);
                              lcd.print(sirLogare);
                              lcd.setCursor(0,1);
                              lcd.printf("RELEU %02d -> ON", Programare[i].Parametrii.Nr_Releu);

                              Programare[i].Parametrii.Deschis=true;
                              sirLog="";
                              sirLog += buff;
                              AppendtoLog(sirLog);
//                              logFile.close();
                            }
                        }
                        if( Programare[i].Parametrii.StopUdare[j] == acum )
                        {
                            if(Programare[i].Parametrii.Deschis && (Programare[i].Parametrii.Definit_Canal == 'A') )
                            {
                                Serial.printf("Releu %d cu GPIO# %d INCHIS\n", Programare[i].Parametrii.Nr_Releu, Programare[i].Parametrii.GPIO_NO_Canal);
                                sprintf(buff, "Releu %d cu GPIO# %d INCHIS", Programare[i].Parametrii.Nr_Releu, Programare[i].Parametrii.GPIO_NO_Canal);
                                digitalWrite(Programare[i].Parametrii.GPIO_NO_Canal, RELAY_OFF);

//                                lcd.clear();
                                sirLogare = DateToString(tmpDate);
                                lcd.setCursor(0,0);
                                lcd.print(sirLogare);
                                lcd.setCursor(0,1);
                                lcd.printf("RELEU %02d -> OFF", Programare[i].Parametrii.Nr_Releu);

                                Programare[i].Parametrii.Deschis=false;
                                sirLog="";
                                sirLog += buff;
//                                logFile = SD.open(slogFile, FILE_APPEND);
                                AppendtoLog(sirLog);
//                                logFile.close();
                            }
                            // Actualizez urmatoarele date de pornire si oprire udare
                            Programare[i].Parametrii.StartUdare[j]  = Programare[i].Parametrii.StartUdare[j]  + TimeSpan(NextWaterDayOffset(Programare[i].Parametrii.StartUdare[j], Programare[i].Parametrii.Zile_Udare),0,0,0);
                            Programare[i].Parametrii.StopUdare[j]   = Programare[i].Parametrii.StopUdare[j]   + TimeSpan(NextWaterDayOffset(Programare[i].Parametrii.StopUdare[j], Programare[i].Parametrii.Zile_Udare),0,0,0);
///////////////////////////////////////////
                            sirON = DateToString(Programare[i].Parametrii.StartUdare[j]);
                            sirOFF = DateToString(Programare[i].Parametrii.StopUdare[j]);

                            sprintf(buff, " Actualizare Start-End STOP UDARE == Releu%02d == Set udare %02d\n", Programare[i].Parametrii.Nr_Releu, j);
                            sirLog="";
                            sirLog += buff;
//                            logFile = SD.open(slogFile, FILE_APPEND);
                            AppendtoLog(sirLog);
                            sirLog= "START: " + sirON + ",   STOP: " + sirOFF;
                            AppendtoLog(sirLog);
//                            logFile.close();
                            Serial.printf(" Actualizare Start-End STOP UDARE Releu%d Set udare %d\n", Programare[i].Parametrii.Nr_Releu, j);
                            DispStEndWater(Programare[i].Parametrii.Nr_Releu, Programare[i].Parametrii.StartUdare[j], Programare[i].Parametrii.StopUdare[j]);
                        }
                      }
                }
        }
  }
}

int NextWaterDayOffset(DateTime xData, String zUdare)
{
  int i, zSapt, indexNextZiX;
  zSapt = xData.dayOfTheWeek();
  if(zSapt == 0)
    zSapt = 6;
  else
    zSapt--;
  i=(zSapt+1)%7;
  indexNextZiX=1;
  while( zUdare.charAt(i) != 'X')
  {
      i++;
      i = i%7;
      indexNextZiX++;
  }
  return indexNextZiX;
}


void AppendtoLog(String s)
{
  String ss="";
  DateTime  t;
  char      tmpSir[100]={0};
  int lung=0;
  t = rtc.now();
  ss = DateToString(t);
  ss += " --> ";
  ss += s;
  lung = ss.length()+1;
  ss.toCharArray(tmpSir,lung);
  logFile = SD.open(slogFile, FILE_APPEND);
  logFile.println(tmpSir);
  logFile.close();
 
}


String DateToString(DateTime& dt) 
{
String  tmpDate="";
char  buff[40]={0};

    sprintf(buff,"%02d/%02d/%04d/ %02d:%02d:%02d",dt.day(), dt.month(), dt.year(),dt.hour(),dt.minute(),dt.second());
    tmpDate += buff;
    return tmpDate;
}


void DispStEndWater(int Releu, const DateTime& dt, const DateTime& dtend) 
{
String  tmpDate="";
char    buff[40];

// return "";
// "12345678901234567890"
// "  R#1 21:45 01m 1   "
// "  R#2 21:46 02m 3   "
// "  R#3 21:47 02m 1   "
// "  R#4 21:47 03m 1   "


//    lcd.clear();
//    lcd.print("Nr Releu ");
//    lcd.print(Releu, DEC);
    Serial.printf("Nr Releu %d\n", Releu);
    Serial.printf("%02d/%02d/%4d %02d:%02d:%02d\n", dt.day(), dt.month(), dt.year(), dt.hour(), dt.minute(), dt.second() );
//    sprintf(buff," %02d/%02d/%4d %02d:%02d:%02d", dt.day(), dt.month(), dt.year(), dt.hour(), dt.minute(), dt.second() );
//    tmpDate += buff;
//    tmpDate.toCharArray(buff, tmpDate.length());
//    lcd.setCursor(0,1);
//    lcd.print(buff);
//    tmpDate = "";
    Serial.printf("%02d/%02d/%4d %02d:%02d:%02d\n", dtend.day(), dtend.month(), dtend.year(), dtend.hour(), dtend.minute(), dtend.second() );
//    sprintf(buff,"%02d/%02d/%4d %02d:%02d:%02d", dtend.day(), dtend.month(), dtend.year(), dtend.hour(), dtend.minute(), dtend.second() );
//    tmpDate += buff;
//    tmpDate.toCharArray(buff, tmpDate.length());
//    lcd.setCursor(0,2);
//    lcd.print(buff);

}



// author apicquot from https://forum.arduino.cc/index.php?topic=228884.0
String IpAddress2String(const IPAddress& ipAddress)
{
  return String(ipAddress[0]) + String(".") +\
  String(ipAddress[1]) + String(".") +\
  String(ipAddress[2]) + String(".") +\
  String(ipAddress[3])  ; 
}