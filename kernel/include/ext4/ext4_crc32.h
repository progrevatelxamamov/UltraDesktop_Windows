 \
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\


 \
\

 \
\
\


#ifndef LWEXT4_EXT4_CRC32C_H_
#define LWEXT4_EXT4_CRC32C_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <ext4_config.h>

#include <stdint.h>

 \
\
\
\

uint32_t ext4_crc32(uint32_t crc, const void *buf, uint32_t size);

 \
\
\
\

uint32_t ext4_crc32c(uint32_t crc, const void *buf, uint32_t size);

#ifdef __cplusplus
}
#endif

#endif  

 \
\

