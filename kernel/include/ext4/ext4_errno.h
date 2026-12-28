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

#ifndef EXT4_ERRNO_H_
#define EXT4_ERRNO_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <ext4_config.h>

#if !CONFIG_HAVE_OWN_ERRNO
#include <errno.h>
#else
#define EPERM 1       
#define ENOENT 2      
#define EIO 5         
#define ENXIO 6       
#define E2BIG 7       
#define ENOMEM 12     
#define EACCES 13     
#define EFAULT 14     
#define EEXIST 17     
#define ENODEV 19     
#define ENOTDIR 20    
#define EISDIR 21     
#define EINVAL 22     
#define EFBIG 27      
#define ENOSPC 28     
#define EROFS 30      
#define EMLINK 31     
#define ERANGE 34     
#define ENOTEMPTY 39  
#define ENODATA 61    
#define ENOTSUP 95    
#endif

#ifndef ENODATA
 #ifdef ENOATTR
 #define ENODATA ENOATTR
 #else
 #define ENODATA 61
 #endif
#endif

#ifndef ENOTSUP
#define ENOTSUP 95
#endif

#ifndef EOK
#define EOK 0
#endif

#ifdef __cplusplus
}
#endif

#endif  

 \
\

