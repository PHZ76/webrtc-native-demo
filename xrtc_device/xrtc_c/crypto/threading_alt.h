#ifndef XRTC_CRYPTO_THREADING_ALT_H_
#define XRTC_CRYPTO_THREADING_ALT_H_

#include "platform/plat_thread.h"

typedef XrtcPlatMutex mbedtls_platform_mutex_t;
typedef XrtcPlatCondVar mbedtls_platform_condition_variable_t;

#endif
