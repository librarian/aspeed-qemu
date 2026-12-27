// SPDX-License-Identifier: GPL-2.0-or-later
/* Send Space through the disposable guest's iKVM session. */
#include "core/session.h"

#include <QCoreApplication>
#include <QImage>
#include <QTimer>
#include <iostream>

static bool solid(const QImage &frame, bool blue)
{
    if (frame.size() != QSize(640, 480)) {
        return false;
    }
    const QRgb first = frame.pixel(0, 0);
    int target = blue ? qBlue(first) : qGreen(first);
    int other = blue ? qGreen(first) : qBlue(first);
    if (target < 230 || qRed(first) + other > 15) {
        return false;
    }
    for (int y = 0; y < frame.height(); y++) {
        for (int x = 0; x < frame.width(); x++) {
            if (frame.pixel(x, y) != first) {
                return false;
            }
        }
    }
    return true;
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    std::string password;
    if (!std::getline(std::cin, password) || password.empty()) {
        return 1;
    }

    aten::Session session;
    bool pressed = false;
    bool released = false;
    QObject::connect(&session, &aten::Session::frameReady, &app,
                     [&](const QImage &frame) {
        if (!pressed && solid(frame, false)) {
            std::cout << "PASS Supermicro iKVM green 640x480" << std::endl;
            pressed = true;
            session.key(0x2c, true);
            QTimer::singleShot(200, &app, [&] {
                session.key(0x2c, false);
                released = true;
                session.refresh();
            });
        } else if (released && solid(frame, true)) {
            std::cout << "PASS USB Space and iKVM blue 640x480" << std::endl;
            app.quit();
        }
    });
    QTimer::singleShot(25000, &app, [&] {
        std::cerr << "Timed out waiting for the "
                  << (pressed ? "blue" : "green") << " iKVM frame\n";
        app.exit(1);
    });
    session.open({
        {"host", "127.0.0.1"}, {"webPort", 38443}, {"user", "ADMIN"},
        {"password", QString::fromStdString(password)},
        {"autoReconnect", false}, {"allowUntrusted", true},
    });
    int result = app.exec();
    session.close();
    aten::Session::waitForShutdown({&session});
    return result;
}
