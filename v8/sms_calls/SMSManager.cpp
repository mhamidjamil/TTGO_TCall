#include "SMSManager.h"
#include <sys/time.h>

namespace {
bool waitForResponse(const String &expected, unsigned long timeoutMs) {
  String buffer;
  unsigned long started = millis();
  while (millis() - started < timeoutMs) {
    while (Serial1.available()) {
      char c = (char)Serial1.read();
      buffer += c;
      if (buffer.indexOf(expected) != -1) {
        return true;
      }
      if (buffer.indexOf("ERROR") != -1) {
        return false;
      }
    }
    delay(10);
  }
  return false;
}

String readAtResponse(unsigned long timeoutMs) {
  String buffer;
  unsigned long started = millis();
  while (millis() - started < timeoutMs) {
    while (Serial1.available()) {
      buffer += (char)Serial1.read();
      if (buffer.indexOf("\r\nOK\r\n") != -1 || buffer.indexOf("\nOK\r\n") != -1 ||
          buffer.indexOf("\r\nERROR\r\n") != -1 || buffer.indexOf("\nERROR\r\n") != -1) {
        return buffer;
      }
    }
    delay(10);
  }
  return buffer;
}

bool sendAtCommand(const String &command, const String &expected, unsigned long timeoutMs) {
  while (Serial1.available()) {
    Serial1.read();
  }
  Serial1.println(command);
  return waitForResponse(expected, timeoutMs);
}
}

bool SMSManager::begin() {
  return sendAtCommand("AT", "OK", 1500) &&
         sendAtCommand("AT+CMGF=1", "OK", 1500) &&
         sendAtCommand("AT+CNMI=2,1,0,0,0", "OK", 1500);
}

bool SMSManager::sendMessage(const String &number, const String &message) {
  return submitMessage(number, message) == SmsSubmission::Sent;
}

SmsSubmission SMSManager::submitMessage(const String &number, const String &message, uint64_t deadlineMs, SmsSubmission deadlineResult) {
  if (!sendAtCommand("AT+CMGF=1", "OK", 1500)) return SmsSubmission::Failed;

  while (Serial1.available()) Serial1.read();
  Serial1.print("AT+CMGS=\"");
  Serial1.print(number);
  Serial1.println("\"");
  if (!waitForResponse(">", 5000)) {
    Serial1.write((char)27);
    return SmsSubmission::Failed;
  }

  timeval now{};
  gettimeofday(&now, nullptr);
  if (deadlineMs && uint64_t(now.tv_sec) * 1000 + now.tv_usec / 1000 >= deadlineMs) {
    Serial1.write((char)27);
    return deadlineResult;
  }
  Serial1.print(message);
  Serial1.write((char)26);

  const unsigned long started = millis();
  String line;
  bool modemReference = false;
  while (millis() - started < 30000UL) {
    while (Serial1.available()) {
      char c = (char)Serial1.read();
      if (c == '\r') continue;
      if (c != '\n') {
        if (line.length() < 120) line += c;
        continue;
      }
      line.trim();
      if (line.startsWith("+CMGS:")) modemReference = true;
      if (line == "OK" && modemReference) return SmsSubmission::Sent;
      if (line.startsWith("+CMS ERROR:") && !modemReference) {
        int code = line.substring(11).toInt();
        if (code == 302 || code == 303 || code == 304 || code == 305 ||
            (code >= 310 && code <= 318) || code == 330 || code == 331) return SmsSubmission::Failed;
        return SmsSubmission::Unknown;
      }
      if (line == "ERROR") return SmsSubmission::Unknown;
      line = "";
    }
    delay(10);
  }
  return SmsSubmission::Unknown;
}

String SMSManager::listMessages() {
  while (Serial1.available()) {
    Serial1.read();
  }
  Serial1.println("AT+CMGL=\"ALL\"");
  return readAtResponse(8000);
}

String SMSManager::readMessage(int index) {
  while (Serial1.available()) {
    Serial1.read();
  }
  Serial1.print("AT+CMGR=");
  Serial1.println(index);
  return readAtResponse(5000);
}

bool SMSManager::deleteMessage(int index) {
  if (index <= 0) {
    return false;
  }
  return sendAtCommand(String("AT+CMGD=") + String(index), "OK", 5000);
}

bool SMSManager::deleteAllMessages() {
  return sendAtCommand("AT+CMGD=1,4", "OK", 10000);
}
