#ifndef CST_VERSION_H
#define CST_VERSION_H

#define CST_VERSION_MAJOR 0
#define CST_VERSION_MINOR 9
#define CST_VERSION_PATCH 12

#define CST_VERSION_STR_(x) #x
#define CST_VERSION_STR(x) CST_VERSION_STR_(x)
#define CST_VERSION                                                            \
  CST_VERSION_STR(CST_VERSION_MAJOR)                                           \
  "." CST_VERSION_STR(CST_VERSION_MINOR) "." CST_VERSION_STR(CST_VERSION_PATCH)

#endif
