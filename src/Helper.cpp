#include "Helper.h"
#include "BleFrame.h"
#include "mbedtls/aes.h"
#include "time.h"

// AES Edilkamin Key
static const byte key[16] = {0x80, 0x29, 0x47, 0x46, 0xdb, 0x35, 0x4d, 0xb7,
                             0x4c, 0x37, 0x01, 0xcf, 0x30, 0xef, 0xdd, 0x65};

static const byte aesIv[16] = {0xda, 0x1a, 0x55, 0x73, 0x49, 0xf2, 0x5c, 0x64,
                               0x1b, 0x1a, 0x21, 0xd2, 0x6f, 0x5b, 0x21, 0x8a};

bool Helper::aesEncrypt(const byte *plainText, byte *output) {
  if (!plainText || !output) return false;
  byte encryptIv[16];
  memcpy(encryptIv, aesIv, sizeof(encryptIv));
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  int result = mbedtls_aes_setkey_enc(&aes, key, 128);
  if (result == 0) {
    result = mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_ENCRYPT, 32, encryptIv,
                                   plainText, output);
  }
  mbedtls_aes_free(&aes);
  return result == 0;
}

bool Helper::aesDecrypt(const byte *cryptedText, byte *output, size_t length) {
  if (!cryptedText || !output || !BleFrame::encryptedSizeValid(length))
    return false;
  byte decryptIv[16];
  memcpy(decryptIv, aesIv, sizeof(decryptIv));
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  int result = mbedtls_aes_setkey_dec(&aes, key, 128);
  if (result == 0) {
    result = mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, length,
                                   decryptIv, cryptedText, output);
  }
  mbedtls_aes_free(&aes);
  return result == 0;
}

void Helper::getNtpTime(const char *ntpServer, long gmtOffset_sec) {
  if (!ntpServer || ntpServer[0] == '\0') {
    Serial.println("NTP server not configured; skipping NTP sync");
    return;
  }
  Serial.println("Fetching time from NTP...");
  struct tm new_ts = {};
  const int daylightOffset_sec = 0;

  // Config time using NTP
  configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);

  // Get RTC time
  if (!getLocalTime(&new_ts)) {
    Serial.println("NTP sync timed out; RTC time not synchronized");
    return;
  }
  char timeStr[64];
  strftime(timeStr, sizeof(timeStr), "%A, %B %d %Y %H:%M:%S", &new_ts);
  Serial.print("Current time obtained from RTC after NTP config is: ");
  Serial.println(timeStr);
}

void Helper::getTimestamp(byte *ts) {
  time_t now;
  time(&now);
  // BigEndian
  ts[3] = now & 0xFF;
  ts[2] = (now >> 8) & 0xFF;
  ts[1] = (now >> 16) & 0xFF;
  ts[0] = (now >> 24) & 0xFF;
}

bool Helper::createBtPacket(byte *cmd, size_t len, byte *btPacket) {
  structDatagram d;
  getTimestamp(d.timestamp);
  byte plain[32];
  if (!BleFrame::buildPlaintext(plain, reinterpret_cast<const byte *>(&d), cmd, len))
    return false;
  return aesEncrypt(plain, btPacket);
}
