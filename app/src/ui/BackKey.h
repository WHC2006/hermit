/* The phone's back key, read before anything else sees the event.
 *
 * Android hands its back button to the window as a Qt::Key_Back key press, and
 * the platform leaves the activity (the window goes away) when nothing takes
 * the key. What takes it here is one layer at a time -- the dialog on top,
 * then the sliding sidebar -- and only while there is a layer: the window's
 * own QML answers which (Main.qml's backLayer()) and closes it (stepBack()).
 *
 * This lives in C++ rather than in a QML Shortcut because a window-level
 * shortcut never sees the key while a modal popup is up: the dialog keeps it
 * (a desktop run that presses Back with the settings dialog open shows the
 * shortcut does not fire, while the drawer -- no popup -- closes fine). A
 * filter on the window runs before the shortcut map, the popup and the focused
 * item, so the same key does the same thing on every platform; with nothing
 * open the key is passed on untouched, which is what leaves the window on a
 * phone and does nothing on a desktop.
 *
 * A window must not be given a second one: installBackKey() installs once. */
#ifndef CST_APP_BACK_KEY_H
#define CST_APP_BACK_KEY_H

class QObject;

namespace app {

/* `window` is the QQuickWindow (the object key events are sent to), `root` the
 * QML root object of that window (the one carrying backLayer()/stepBack()).
 * The filter is owned by the window. */
void installBackKey(QObject *window, QObject *root);

}  // namespace app

#endif  // CST_APP_BACK_KEY_H
