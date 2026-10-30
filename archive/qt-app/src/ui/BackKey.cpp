#include "ui/BackKey.h"

#include <QEvent>
#include <QKeyEvent>
#include <QMetaObject>
#include <QObject>
#include <QVariant>

namespace app {
namespace {

class BackKeyFilter : public QObject {
 public:
  BackKeyFilter(QObject *window, QObject *root)
      : QObject(window), m_window(window), m_root(root) {}

 protected:
  bool eventFilter(QObject *watched, QEvent *event) override {
    if (!m_root || watched != m_window ||
        (event->type() != QEvent::KeyPress &&
         event->type() != QEvent::KeyRelease))
      return QObject::eventFilter(watched, event);
    QKeyEvent *key = static_cast<QKeyEvent *>(event);
    if (key->key() != Qt::Key_Back)
      return QObject::eventFilter(watched, event);
    /* The key is down and up: a press that was taken is followed by a release
     * that goes with it, so the platform never sees half of a key it did not
     * get. */
    if (event->type() == QEvent::KeyRelease)
      return m_tookPress ? (m_tookPress = false, true)
                         : QObject::eventFilter(watched, event);
    QVariant layer;
    if (!QMetaObject::invokeMethod(m_root, "backLayer",
                                   Q_RETURN_ARG(QVariant, layer)))
      return QObject::eventFilter(watched, event);
    if (layer.toString().isEmpty())
      return QObject::eventFilter(watched, event); /* nothing open: not ours */
    /* One layer back, on the next turn of the event loop (the dialogs insist,
     * see Main.qml's stepBack). The key is spent: the window stays. */
    QMetaObject::invokeMethod(m_root, "stepBack");
    m_tookPress = true;
    return true;
  }

 private:
  QObject *m_window;       /* whose keys are read; outlives this filter */
  QObject *m_root;         /* the window's QML root */
  bool m_tookPress = false;
};

}  // namespace

void installBackKey(QObject *window, QObject *root) {
  if (!window || !root)
    return;
  /* On the application, not on the window: a key press arrives here as an
   * event sent to the window, but a filter installed on the window itself
   * never sees one (measured -- a window-installed filter stayed silent while
   * the same key closed the drawer through a QML Shortcut). The filter keeps
   * to `window`'s own events, so nothing else in the process is touched. */
  QCoreApplication::instance()->installEventFilter(
      new BackKeyFilter(window, root));
}

}  // namespace app
