// SPDX-License-Identifier: GPL-2.0-or-later
/* Send Space through the disposable guest's iKVM session. */
#include "core/session.h"

#include <QCoreApplication>
#include <QTimer>
#include <iostream>

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    std::string password;
    if (!std::getline(std::cin, password) || password.empty()) {
        return 1;
    }

    aten::Session session;
    QObject::connect(&session, &aten::Session::frameReady, &app, [&] {
        QTimer::singleShot(200, &app, [&] { session.key(0x2c, true); });
        QTimer::singleShot(400, &app, [&] { session.key(0x2c, false); });
        QTimer::singleShot(1000, &app, [&] { app.quit(); });
    }, Qt::SingleShotConnection);
    QTimer::singleShot(20000, &app, [&] { app.exit(1); });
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
