/*
 * Copyright (C) 2020  Anthony Doud & Joel Baranick
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "SS2KLog.h"
#include "Main.h"
#include <type_traits>

LogHandler logHandler = LogHandler();

uint8_t LogHandler::_messageBuffer[LOG_BUFFER_SIZE_BYTES];

LogHandler::LogHandler() : _logBufferMutex(xSemaphoreCreateMutex()) {
  _messageBufferHandle = xMessageBufferCreateStatic(LOG_BUFFER_SIZE_BYTES, _messageBuffer, &_messageBufferStruct);
}

void LogHandler::addAppender(ILogAppender *appender) { _appenders.push_back(appender); }

void LogHandler::initialize() {
  for (ILogAppender *appender : _appenders) {
    appender->Initialize();
  }
}

void LogHandler::writeLogs() {
  const size_t buffer_size = 512;
  char buffer[buffer_size];

  for (int index = 0; index < 100; index++) {
    size_t receivedBytes = xMessageBufferReceive(_messageBufferHandle, &buffer, buffer_size - 1, 0);
    if (receivedBytes == 0) {
      return;
    }
    buffer[receivedBytes] = '\0';

    for (ILogAppender *appender : _appenders) {
        appender->Log(buffer);
    }
  }
  SS2K_LOG(LOG_HANDLER_TAG, "Exit writeLogs(). Messages remaining in buffer.");
}

void LogHandler::writev(esp_log_level_t level, const char *module, const char *format, va_list args) {
  if (_messageBufferHandle == NULL) {
    ESP_LOGE(LOG_HANDLER_TAG, "Can not send log message. Message Buffer is NULL");
    return;
  }

  if (xSemaphoreTake(_logBufferMutex, 10) == pdFALSE) {
    // Must use ESP_LOG here using of SSK_LOG creates dead lock
    ESP_LOGE(LOG_HANDLER_TAG, "Can not write log message. Write is blocked by other task.");
    return;
  }

  // Static because callers log from small stacks, such as the Bluetooth host task. The mutex guards both buffers.
  static char formatString[256];
  snprintf(formatString, sizeof(formatString), "[%6lu][%c](%s): %s", millis(), _logLevelToLetter(level), module, format);

  const size_t buffer_size = 512;
  static char buffer[buffer_size];
  int written = vsnprintf(buffer, buffer_size, formatString, args);
  if (written < 0) {
    buffer[0] = '\0';
    written = 0;
  }

  size_t bytesToSend = static_cast<size_t>(written);
  if (bytesToSend >= buffer_size) {
    bytesToSend = buffer_size - 1;
  }

  xMessageBufferSend(_messageBufferHandle, buffer, bytesToSend, 0);

  // Default logger -> write all to serial if connected. One write per line, so a
  // line and its ending are kept or dropped together when USB CDC has no room.
  if (Serial) {
    if (bytesToSend > buffer_size - 2) {
      bytesToSend = buffer_size - 2;
    }
    buffer[bytesToSend++] = '\r';
    buffer[bytesToSend++] = '\n';
    Serial.write(buffer, bytesToSend);
  }
  xSemaphoreGive(_logBufferMutex);
}

char LogHandler::_logLevelToLetter(esp_log_level_t level) {
  switch (level) {
    case ESP_LOG_ERROR:
      return 'E';
    case ESP_LOG_WARN:
      return 'W';
    case ESP_LOG_INFO:
      return 'I';
    case ESP_LOG_DEBUG:
      return 'D';
    case ESP_LOG_VERBOSE:
      return 'V';
  }
  return ' ';
}

void ss2k_remove_newlines(std::string *str) {
  std::string::size_type pos = 0;
  while ((pos = (*str).find("\n", pos)) != std::string::npos) {
    (*str).replace(pos, 1, " ");
  }
}

template <typename T>
std::string toHexString(const T *data, size_t dataLength) {
  static_assert(std::is_same<T, uint8_t>::value || std::is_same<T, char>::value, "toHexString only supports uint8_t and char data");

  std::string result;
  if (data == nullptr || dataLength == 0) {
    return result;
  }

  result.reserve((dataLength * 3) - 1);
  char byteBuffer[4];
  for (size_t index = 0; index < dataLength; ++index) {
    snprintf(byteBuffer, sizeof(byteBuffer), "%02x", static_cast<unsigned char>(data[index]));
    result += byteBuffer;
    if (index + 1 < dataLength) {
      result += ' ';
    }
  }

  return result;
}

template std::string toHexString<uint8_t>(const uint8_t *data, size_t dataLength);
template std::string toHexString<char>(const char *data, size_t dataLength);

template <typename T>
int ss2k_log_hex_to_buffer(const T *data, const size_t data_length, char *buffer, const int buffer_offset, const size_t buffer_length) {
  static_assert(std::is_same<T, byte>::value || std::is_same<T, char>::value, "ss2k_log_hex_to_buffer only supports byte and char data");

  int written = 0;
  for (int data_offset = 0; data_offset < data_length; data_offset++) {
    written += snprintf(buffer + buffer_offset + written, buffer_length - written + buffer_offset, "%02x ", static_cast<unsigned char>(*(data + data_offset)));
  }
  return written;
}

template int ss2k_log_hex_to_buffer<byte>(const byte *data, const size_t data_length, char *buffer, const int buffer_offset, const size_t buffer_length);
template int ss2k_log_hex_to_buffer<char>(const char *data, const size_t data_length, char *buffer, const int buffer_offset, const size_t buffer_length);

void ss2k_log_write(esp_log_level_t level, const char *module, const char *format, ...) {
  va_list args;
  va_start(args, format);
  logHandler.writev(level, module, format, args);
  va_end(args);
}
