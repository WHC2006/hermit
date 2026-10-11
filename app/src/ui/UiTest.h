/* The --uitest entry point: see UiTest.cpp for what it drives. */

#ifndef CST_APP_UITEST_H
#define CST_APP_UITEST_H

#include <QString>

#include "core/AgentCore.h"

namespace app {

/* Loads the window, drives its controls with synthesized mouse/touch input
 * (and a resize to the compact layout), prints one line per check and returns
 * how many failed as the process exit code. `size` is the usual WxH string,
 * empty for the default. */
int runUiTest(AgentCore &core, const QString &size);

}  // namespace app

#endif /* CST_APP_UITEST_H */
