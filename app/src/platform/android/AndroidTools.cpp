/* Platform tools on Android, implemented by the app: the same contract as
 * app/src/platform/linux/NotifyTool.cpp, with Android APIs behind it.
 *
 * The engine only ever sees the capability: `platforms = kAndroidOnly` (the
 * engine reports "android" when it was compiled with the NDK, see
 * src/tools/registry.c: cst_platform_name()) plus an `available` probe decide
 * whether a tool reaches the prompt and tools[] at all -- a Termux build on
 * the same device reports "termux" and gets the android tools too, an APK
 * never gets the desktop ones. `owner = "app:android"` is what
 * unregisterPlatformTools() drops again.
 *
 * WHERE THE CODE RUNS: `run_ex` is called on the turn's worker thread, never
 * on the GUI thread. JNI calls are fine from any thread (QJniEnvironment
 * attaches it), Qt GUI objects are not -- a tool that needs the widget tree
 * has to hop back with a blocking queued call.
 *
 * WHAT GOES HERE (one at a time, each with its own probe):
 *   notification_send   NotificationChannel + NotificationManager through
 *                       JNI; hidden until POST_NOTIFICATIONS is granted
 *                       (Android 13+), which the UI asks for on first use.
 *   clipboard_get/set   the phone clipboard through Qt's QClipboard, taking
 *                       the name of the desktop tool that cannot work here
 *                       (see app/README.md: a front end may shadow a built-in
 *                       that has no working backend on its host).
 *   share               ACTION_SEND of a file or text through the system share
 *                       sheet -- the phone's answer to "show this to the user".
 *
 * Nothing is registered yet: the first APK ships the engine, the window and
 * the tool contract, and the tools above arrive next (docs/android.md). */
#include <QString>

#include "core/AgentCore.h"
#include "core/ToolProvider.h"

namespace app {

int platformRegisterAndroid(AgentCore *core) {
  if (!core)
    return 0;
  return 0; /* no Android tools yet */
}

}  // namespace app
