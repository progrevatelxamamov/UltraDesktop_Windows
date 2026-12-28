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


#ifndef EXT4_CONFIG_H_
#define EXT4_CONFIG_H_

#ifdef __cplusplus
extern "C" {
#endif

#ifndef CONFIG_USE_DEFAULT_CFG
#define CONFIG_USE_DEFAULT_CFG 1
#endif

#if !CONFIG_USE_DEFAULT_CFG
#include "generated/ext4_config.h"
#endif

 

#define F_SET_EXT2 2
#define F_SET_EXT3 3
#define F_SET_EXT4 4

#ifndef CONFIG_EXT_FEATURE_SET_LVL
#define CONFIG_EXT_FEATURE_SET_LVL F_SET_EXT4
#endif

 

#if CONFIG_EXT_FEATURE_SET_LVL == F_SET_EXT2
 
#define CONFIG_SUPPORTED_FCOM EXT2_SUPPORTED_FCOM
#define CONFIG_SUPPORTED_FINCOM (EXT2_SUPPORTED_FINCOM | EXT_FINCOM_IGNORED)
#define CONFIG_SUPPORTED_FRO_COM EXT2_SUPPORTED_FRO_COM

#elif CONFIG_EXT_FEATURE_SET_LVL == F_SET_EXT3
 
#define CONFIG_SUPPORTED_FCOM EXT3_SUPPORTED_FCOM
#define CONFIG_SUPPORTED_FINCOM (EXT3_SUPPORTED_FINCOM | EXT_FINCOM_IGNORED)
#define CONFIG_SUPPORTED_FRO_COM EXT3_SUPPORTED_FRO_COM
#elif CONFIG_EXT_FEATURE_SET_LVL == F_SET_EXT4
 
#define CONFIG_SUPPORTED_FCOM EXT4_SUPPORTED_FCOM
#define CONFIG_SUPPORTED_FINCOM (EXT4_SUPPORTED_FINCOM | EXT_FINCOM_IGNORED)
#define CONFIG_SUPPORTED_FRO_COM EXT4_SUPPORTED_FRO_COM
#else
#define "Unsupported CONFIG_EXT_FEATURE_SET_LVL"
#endif

#define CONFIG_DIR_INDEX_ENABLE (CONFIG_SUPPORTED_FCOM & EXT4_FCOM_DIR_INDEX)
#define CONFIG_EXTENT_ENABLE (CONFIG_SUPPORTED_FINCOM & EXT4_FINCOM_EXTENTS)
#define CONFIG_META_CSUM_ENABLE (CONFIG_SUPPORTED_FRO_COM & EXT4_FRO_COM_METADATA_CSUM)

 

 
#ifndef CONFIG_JOURNALING_ENABLE
#define CONFIG_JOURNALING_ENABLE 1
#endif

 
#ifndef CONFIG_XATTR_ENABLE
#define CONFIG_XATTR_ENABLE 1
#endif

 
#ifndef CONFIG_EXTENTS_ENABLE
#define CONFIG_EXTENTS_ENABLE 1
#endif

 
#ifndef CONFIG_HAVE_OWN_ERRNO
#define CONFIG_HAVE_OWN_ERRNO 0
#endif

 
#ifndef CONFIG_DEBUG_PRINTF
#define CONFIG_DEBUG_PRINTF 0
#endif

 
#ifndef CONFIG_DEBUG_ASSERT
#define CONFIG_DEBUG_ASSERT 0
#endif

 
#ifndef CONFIG_HAVE_OWN_ASSERT
#define CONFIG_HAVE_OWN_ASSERT 1
#endif

 
#ifndef CONFIG_BLOCK_DEV_ENABLE_STATS
#define CONFIG_BLOCK_DEV_ENABLE_STATS 0
#endif

 
#ifndef CONFIG_BLOCK_DEV_CACHE_SIZE
#define CONFIG_BLOCK_DEV_CACHE_SIZE 8
#endif


 
#ifndef CONFIG_EXT4_MAX_BLOCKDEV_NAME
#define CONFIG_EXT4_MAX_BLOCKDEV_NAME 32
#endif


 
#ifndef CONFIG_EXT4_BLOCKDEVS_COUNT
#define CONFIG_EXT4_BLOCKDEVS_COUNT 10
#endif

 
#ifndef CONFIG_EXT4_MAX_MP_NAME
#define CONFIG_EXT4_MAX_MP_NAME 64
#endif

 
#ifndef CONFIG_EXT4_MOUNTPOINTS_COUNT
#define CONFIG_EXT4_MOUNTPOINTS_COUNT 10
#endif

 
#ifndef CONFIG_HAVE_OWN_OFLAGS
#define CONFIG_HAVE_OWN_OFLAGS 1
#endif

 \

#ifndef CONFIG_MAX_TRUNCATE_SIZE
#define CONFIG_MAX_TRUNCATE_SIZE (16ul * 1024ul * 1024ul)
#endif


 
#ifndef CONFIG_UNALIGNED_ACCESS
#define CONFIG_UNALIGNED_ACCESS 0
#endif

 \
\
\

#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) &&                \
    defined(__ORDER_LITTLE_ENDIAN__)
 
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define EXT4_COMPILER_BIG_ENDIAN 1
#elif __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define EXT4_COMPILER_BIG_ENDIAN 0
#endif
#elif defined(__IAR_SYSTEMS_ICC__) && defined(__LITTLE_ENDIAN__)
 
#if __LITTLE_ENDIAN__
#define EXT4_COMPILER_BIG_ENDIAN 0
#else
#define EXT4_COMPILER_BIG_ENDIAN 1
#endif
#elif defined(__BIG_ENDIAN__) || defined(__ARMEB__) ||                        \
    defined(__THUMBEB__) || defined(__AARCH64EB__) || defined(_MIPSEB) ||      \
    defined(__MIPSEB) || defined(__MIPSEB__) ||                                \
    (defined(__CC_ARM) && defined(__BIG_ENDIAN))
#define EXT4_COMPILER_BIG_ENDIAN 1
#elif defined(__LITTLE_ENDIAN__) || defined(__ARMEL__) ||                     \
    defined(__THUMBEL__) || defined(__AARCH64EL__) || defined(_MIPSEL) ||      \
    defined(__MIPSEL) || defined(__MIPSEL__) || defined(_MSC_VER) ||           \
    defined(__i386__) || defined(__x86_64__) || defined(__AVR__) ||            \
    defined(__MSP430__) || defined(__CC_ARM)
#define EXT4_COMPILER_BIG_ENDIAN 0
#endif

#if defined(CONFIG_BIG_ENDIAN) && (-CONFIG_BIG_ENDIAN - 1 == 1)
 
#undef CONFIG_BIG_ENDIAN
#define CONFIG_BIG_ENDIAN 1
#endif

#ifndef CONFIG_BIG_ENDIAN
#ifdef EXT4_COMPILER_BIG_ENDIAN
#define CONFIG_BIG_ENDIAN EXT4_COMPILER_BIG_ENDIAN
#else
 
#define CONFIG_BIG_ENDIAN 0
#endif
#elif defined(EXT4_COMPILER_BIG_ENDIAN) &&                                     \
    ((CONFIG_BIG_ENDIAN != 0) != (EXT4_COMPILER_BIG_ENDIAN != 0))
#error "CONFIG_BIG_ENDIAN contradicts the byte order of the compiler target"
#endif

 \

#ifndef CONFIG_USE_USER_MALLOC
#define CONFIG_USE_USER_MALLOC 0
#endif

#ifdef __cplusplus
}
#endif

#endif  

 \
\

