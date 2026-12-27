// SPDX-License-Identifier: GPL-2.0-or-later
/* Exercise QATENtion's real power controls against the disposable BMC. */
#include "core/session.h"

#include <QCoreApplication>
#include <QSocketNotifier>
#include <iostream>

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    std::string password;
    if (!std::getline(std::cin, password) || password.empty()) {
        return 1;
    }

    aten::Session session;
    int previous = -1;
    QObject::connect(&session, &aten::Session::stateChanged, &app, [&] {
        int state = session.hostPower();
        if (!session.connected() && previous >= 0) {
            previous = -1;
            std::cout << "disconnected" << std::endl;
            std::cerr << "iKVM connection lost" << std::endl;
            app.exit(1);
        }
        if (session.powerControls() && state >= 0 && state != previous) {
            previous = state;
            std::cout << (state ? "on" : "off") << std::endl;
        }
    });
    QSocketNotifier input(0, QSocketNotifier::Read);
    QObject::connect(&input, &QSocketNotifier::activated, &app, [&] {
        std::string line;
        if (!std::getline(std::cin, line)) {
            app.quit();
        } else if (line.size() == 1 && line[0] >= '0' && line[0] <= '3'
                   && session.powerControls()) {
            session.power(line[0] - '0');
        } else {
            app.exit(1);
        }
    });
    session.open({
        {"host", "127.0.0.1"}, {"webPort", 38443}, {"user", "ADMIN"},
        {"password", QString::fromStdString(password)},
        {"autoReconnect", false}, {"allowUntrusted", true},
    });
    int result = app.exec();
    previous = -1;
    session.close();
    aten::Session::waitForShutdown({&session});
    return result;
}
