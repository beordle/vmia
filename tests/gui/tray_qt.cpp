#include <QApplication>
#include <QColor>
#include <QLabel>
#include <QMenu>
#include <QPixmap>
#include <QPushButton>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QVBoxLayout>
#include <cstdio>

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        std::fputs("tray=unavailable\n", stderr);
        return 2;
    }

    QWidget window;
    window.setWindowTitle("VMIA Qt Tray");
    window.resize(420, 200);
    QVBoxLayout layout(&window);
    QLabel status("Menu action has not run");
    QPushButton hide("Hide to tray");
    layout.addWidget(&status);
    layout.addWidget(&hide);

    QPixmap pixmap(24, 24);
    pixmap.fill(QColor(27, 134, 208));
    QSystemTrayIcon tray{QIcon(pixmap)};
    tray.setToolTip("VMIA Qt Tray Probe");
    QMenu menu;
    QAction *change = menu.addAction("Change text");
    QAction *quit = menu.addAction("Quit Qt probe");
    tray.setContextMenu(&menu);
    QObject::connect(&hide, &QPushButton::clicked, [&] {
        window.hide();
        std::puts("window=hidden");
        std::fflush(stdout);
    });
    QObject::connect(&tray, &QSystemTrayIcon::activated, [&](QSystemTrayIcon::ActivationReason reason) {
        if (reason != QSystemTrayIcon::Trigger) return;
        window.show();
        window.raise();
        std::puts("window=restored");
        std::fflush(stdout);
    });
    QObject::connect(change, &QAction::triggered, [&] {
        status.setText("Menu action ran");
        window.setWindowTitle("VMIA Qt Tray — menu action ran");
        std::puts("menu=changed");
        std::fflush(stdout);
    });
    QObject::connect(quit, &QAction::triggered, [&] {
        std::puts("menu=quit");
        std::fflush(stdout);
        app.quit();
    });
    tray.show();
    window.show();
    if (app.arguments().contains("--hide-after-start")) QTimer::singleShot(1500, &hide, &QPushButton::click);
    std::puts("tray=ready");
    std::fflush(stdout);
    return app.exec();
}
