/* Icons from the desktop's icon theme (Breeze on KDE).
 *
 * The window did its icons with unicode glyphs (a clip emoji for attach, a
 * gear, a hamburger): they render in whatever font happens to cover them --
 * colour emoji in a grey toolbar -- and on a machine without that glyph they
 * are a box. Every other desktop app asks the icon theme instead, and Qt
 * Quick has no image provider for it without Kirigami, so this is one:
 *
 *   image://csttheme/<icon-name>?color=%23rrggbb
 *
 * The icon is looked up with QIcon::fromTheme() in the desktop's theme
 * (breeze-dark on a KDE desktop, Breeze as fallback), tinted to the asked-for
 * color and rendered at the requested size. An unknown name yields a null
 * image, which QML sees as Image.Error -- that is the hook for a glyph
 * fallback, used on a machine with no icon theme at all. */

#ifndef CST_APP_THEMEICONS_H
#define CST_APP_THEMEICONS_H

#include <QImage>
#include <QQuickImageProvider>
#include <QString>

class QQmlApplicationEngine;

namespace app {

class ThemeIconProvider : public QQuickImageProvider {
 public:
  ThemeIconProvider();
  QImage requestImage(const QString &id, QSize *size,
                      const QSize &requestedSize) override;
};

/* Points Qt at the desktop's icon theme and registers image://csttheme/.
 * Call it on every engine that loads the window (main.cpp and --uitest). */
void installThemeIcons(QQmlApplicationEngine *engine);

/* The theme Qt was left on, for --selftest and the README. */
QString iconThemeName();

/* Whether the theme has this icon (what the fallback glyphs are for). */
bool themeIconAvailable(const QString &name);

}  // namespace app

#endif /* CST_APP_THEMEICONS_H */
