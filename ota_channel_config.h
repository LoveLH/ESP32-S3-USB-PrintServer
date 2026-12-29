#ifndef OTA_CHANNEL_CONFIG_H
#define OTA_CHANNEL_CONFIG_H

// Customer units ship without an online channel until the vendor supplies all 3.
// Optional local file: ota_channel_local.h (ignored by Git). No private signing key,
// cloud access key, or bearer token belongs in device firmware.
#if __has_include("ota_channel_local.h")
#include "ota_channel_local.h"
#endif
#ifndef OTA_MANIFEST_URL
#define OTA_MANIFEST_URL ""   // eg https://updates.example.com/printserver/stable/manifest.v1
#endif
#ifndef OTA_ROOT_CA_PEM
#define OTA_ROOT_CA_PEM ""    // PEM of trusted issuing root CA
#endif
#ifndef OTA_SIGNING_PUBLIC_KEY_PEM
#define OTA_SIGNING_PUBLIC_KEY_PEM "" // P-256 ECDSA PEM public key, not the private key
#endif
#ifndef OTA_NTP_SERVER
#define OTA_NTP_SERVER "pool.ntp.org" // used only when device clock is not valid
#endif

// This is the app-image compatibility family, not the USB printer's model.
#define OTA_PRODUCT_MODEL "esp32s3-usb-printserver-ota4m"
#define OTA_RELEASE_CHANNEL "stable"
#define OTA_MANIFEST_MAX_SIZE 2048
#define OTA_CHECK_TIMEOUT_MS 30000UL
#define OTA_DOWNLOAD_TIMEOUT_MS 180000UL
#define OTA_IO_TIMEOUT_MS 8000UL
#define OTA_CANDIDATE_TTL_MS 600000UL

#endif
