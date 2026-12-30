#ifndef V8_SMS_MANAGER_H
#define V8_SMS_MANAGER_H

#include <Arduino.h>

enum class SmsSubmission : uint8_t { Sending = 1, Sent, Failed, Unknown, Expired };

class SMSManager {
public:
  bool begin();
  bool sendMessage(const String &number, const String &message);
  SmsSubmission submitMessage(const String &number, const String &message, uint64_t deadlineMs = 0,
                              SmsSubmission deadlineResult = SmsSubmission::Unknown);
  String listMessages();
  String readMessage(int index);
  bool deleteMessage(int index);
  bool deleteAllMessages();
};

#endif
