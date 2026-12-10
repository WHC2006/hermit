#ifndef CST_VERSION_H
#define CST_VERSION_H

#define CST_VERSION_MAJOR 1
#define CST_VERSION_MINOR 2
#define CST_VERSION_PATCH 24

#define CST_VERSION_STR_(x) #x
#define CST_VERSION_STR(x) CST_VERSION_STR_(x)
#define CST_VERSION                                                            \
  CST_VERSION_STR(CST_VERSION_MAJOR)                                           \
  "." CST_VERSION_STR(CST_VERSION_MINOR) "." CST_VERSION_STR(CST_VERSION_PATCH)

#endif
