// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
// SPDX-FileCopyrightText: 2023 Harald Sitter <sitter@kde.org>

#include <optional>

#include <QDebug>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include "interaction.h"

using namespace Qt::StringLiterals;

#include <KWayland/Client/connection_thread.h>
#include <KWayland/Client/plasmawindowmanagement.h>
#include <KWayland/Client/registry.h>
#include <QDBusConnectionInterface>
#include <QEventLoop>
#include <QTimer>

namespace
{
std::optional<wl_keyboard_key_state> typeToKeyState(QStringView type)
{
    if (type == QLatin1String("keyDown")) {
        return WL_KEYBOARD_KEY_STATE_PRESSED;
    }
    if (type == QLatin1String("keyUp")) {
        return WL_KEYBOARD_KEY_STATE_RELEASED;
    }
    qWarning() << "unsupported keyboard action type" << type;
    return {};
}
} // namespace

class GeometryResolver : public QObject
{
    Q_OBJECT

    static constexpr auto EXTENSION_PATH = "/org/kde/plasma/a11y/atspi/extension"_L1;
    static constexpr auto EXTENSION_INTERFACE = "org.kde.plasma.a11y.atspi.extension"_L1;
public:
    explicit GeometryResolver(QObject *parent = nullptr)
        : QObject(parent)
    {
        m_registry.create(m_connection.get());
        QObject::connect(&m_registry, &KWayland::Client::Registry::plasmaWindowManagementAnnounced, [this](quint32 name, quint32 version) {
            m_windowManagement.reset(m_registry.createPlasmaWindowManagement(name, version));
            Q_EMIT ready();
        });
        m_registry.setup();
    }

    QRect globalGeometryFor(const QString &accessibleId, uint pid)
    {
        const auto service = serviceName(pid);
        if (service.isEmpty()) {
            qWarning() << "No service on the a11y bus for pid" << pid;
            return {};
        }
        auto request = QDBusMessage::createMethodCall(service, EXTENSION_PATH, EXTENSION_INTERFACE, QStringLiteral("accessibleProperties"));
        request << accessibleId;
        const QDBusReply<QVariantHash> reply = connection().call(request);
        const auto hash = reply.value();
        if (hash.isEmpty()) {
            qWarning() << "Failed to get properties of accessible" << accessibleId << reply.error();
            return {};
        }

        // This is the geometry of the accessible relative to its window.
        QRect accessibleRect(hash.value(QStringLiteral("rect.x")).toInt(),
                             hash.value(QStringLiteral("rect.y")).toInt(),
                             hash.value(QStringLiteral("rect.width")).toInt(),
                             hash.value(QStringLiteral("rect.height")).toInt());

        const auto windowRect = windowGeometry(pid,
                                               hash.value(QStringLiteral("window.title")).toString(),
                                               QSize(hash.value(QStringLiteral("window.width")).toInt(), hash.value(QStringLiteral("window.height")).toInt()));
        if (windowRect.isEmpty()) {
            qWarning() << "Failed to find window of accessible" << accessibleId;
            return {};
        }

        // We translate the relative coordinates of the accessible to the global coordinates of the window
        return accessibleRect.translated(windowRect.topLeft());
    }

Q_SIGNALS:
    void ready();

private:
    static QDBusConnection connection()
    {
        static const auto connection = []() -> QDBusConnection {
            auto request = QDBusMessage::createMethodCall(u"org.a11y.Bus"_s, u"/org/a11y/bus"_s, u"org.a11y.Bus"_s, u"GetAddress"_s);
            const QDBusReply<QString> address = QDBusConnection::sessionBus().call(request);
            return QDBusConnection::connectToBus(address.value(), u"a11y"_s);
        }();
        return connection;
    }

    static QString serviceName(uint pid)
    {
        const auto serviceNames = connection().interface()->registeredServiceNames().value();
        const auto it = std::ranges::find_if(serviceNames, [pid](const auto &service) -> bool {
            return connection().interface()->servicePid(service).value() == pid;
        });
        return it == serviceNames.cend() ? QString() : *it;
    }

    QRect windowGeometry(uint pid, const QString &title, const QSize &size)
    {
        const auto find = [&]() -> QRect {
            const auto windows = m_windowManagement->windows();
            for (const auto &window : windows) {
                // KWin may append " <N>" to duplicate titles.
                if (window->pid() == pid && window->clientGeometry().size() == size
                    && (window->title() == title || window->title().startsWith(title + " <"_L1))) {
                    return window->clientGeometry();
                }
            }
            return {};
        };

        // Wait for the winow to be created so we can get its state.
        QEventLoop loop;
        connect(m_windowManagement.get(), &KWayland::Client::PlasmaWindowManagement::windowCreated, &loop, &QEventLoop::quit);
        QTimer timeout;
        timeout.setSingleShot(true);
        connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        timeout.start(std::chrono::seconds(5));
        for (auto geometry = find(); timeout.isActive(); geometry = find()) {
            if (!geometry.isEmpty()) {
                return geometry;
            }
            loop.exec();
        }
        return find();
    }

    std::unique_ptr<KWayland::Client::ConnectionThread> m_connection{KWayland::Client::ConnectionThread::fromApplication()};
    KWayland::Client::Registry m_registry;
    std::unique_ptr<KWayland::Client::PlasmaWindowManagement> m_windowManagement;
};

void runActions(QFile &actionFile, GeometryResolver &geometryResolver)
{
    std::vector<BaseAction *> actions;

    const auto document = QJsonDocument::fromJson(actionFile.readAll());
    const auto jsonObject = document.object();
    const auto jsonActions = jsonObject.value(QStringLiteral("actions")).toArray();
    for (const auto &jsonActionSet : jsonActions) {
        if (auto inputType = jsonActionSet[QLatin1String("type")]; inputType == QLatin1String("key")) {
            for (const auto &jsonAction : jsonActionSet[QStringLiteral("actions")].toArray()) {
                const auto hash = jsonAction.toObject().toVariantHash();
                const auto type = hash.value(QStringLiteral("type")).toString();
                BaseAction *action = nullptr;

                if (type == QLatin1String("pause")) {
                    const ulong duration = hash.value(QStringLiteral("duration")).value<ulong>();
                    action = new PauseAction(duration);
                } else {
                    const auto string = hash.value(QStringLiteral("value")).toString();
                    const QChar *character = string.unicode();
                    action = new KeyboardAction(*character, typeToKeyState(type).value_or(WL_KEYBOARD_KEY_STATE_RELEASED));
                }

                actions.emplace_back(action);
            }
        } else if (inputType == QLatin1String("pointer")) {
            /*
              https://github.com/SeleniumHQ/selenium/blob/6620bce4e8e9da1fee3ec5a5547afa7dece3f80e/py/selenium/webdriver/common/actions/pointer_input.py#L66
                def encode(self):
                    return {"type": self.type, "parameters": {"pointerType": self.kind}, "id": self.name, "actions": self.actions}
             */
            const QString id = jsonActionSet[QLatin1String("id")].toString(QStringLiteral("Default"));

            PointerAction::PointerKind pointerTypeInt = PointerAction::PointerKind::Mouse;
            if (const QString pointerType = jsonActionSet[QLatin1String("parameters")].toObject().toVariantHash()[QStringLiteral("pointerType")].toString();
                pointerType == QLatin1String("touch")) {
                pointerTypeInt = PointerAction::PointerKind::Touch;
            } else if (pointerType == QLatin1String("pen")) {
                pointerTypeInt = PointerAction::PointerKind::Pen;
            }

            const auto pointerActions = jsonActionSet[QLatin1String("actions")].toArray();
            for (const auto &pointerAction : pointerActions) {
                const auto hash = pointerAction.toObject().toVariantHash();
                const auto duration = hash.value(QStringLiteral("duration")).value<ulong>();

                PointerAction::ActionType actionTypeInt = PointerAction::ActionType::Cancel;
                if (const QString actionType = hash.value(QStringLiteral("type")).toString(); actionType == QLatin1String("pointerDown")) {
                    actionTypeInt = PointerAction::ActionType::Down;
                } else if (actionType == QLatin1String("pointerUp")) {
                    actionTypeInt = PointerAction::ActionType::Up;
                } else if (actionType == QLatin1String("pointerMove")) {
                    actionTypeInt = PointerAction::ActionType::Move;
                } else if (actionType == QLatin1String("pause")) {
                    actions.emplace_back(new PauseAction(duration));
                    continue;
                }

                PointerAction::Button button = PointerAction::Button::Left;
                if (pointerTypeInt == PointerAction::PointerKind::Mouse) {
                    button = static_cast<PointerAction::Button>(hash.value(QStringLiteral("button")).toInt());
                }

                auto action = new PointerAction(pointerTypeInt, id, actionTypeInt, button, duration);

                if (actionTypeInt == PointerAction::ActionType::Move) {
                    const int x = hash.value(QStringLiteral("x")).toInt();
                    const int y = hash.value(QStringLiteral("y")).toInt();

                    // Positions relative to elements are ignored since at-spi2 can't report correct element positions.
                    const auto variantValue = hash.value(QStringLiteral("origin"));
                    if (variantValue.toString() == QLatin1String("pointer")) {
                        action->setPosition({x, y}, PointerAction::Origin::Pointer);
                    } else if (variantValue.toString() == QLatin1String("viewport")) {
                        action->setPosition({x, y}, PointerAction::Origin::Viewport);
                    } else {
                        const auto hash = variantValue.toHash();
                        const auto element = hash.value(QStringLiteral("element-6066-11e4-a52e-4f735466cecf")).toString();
                        if (element.isEmpty()) {
                            qWarning() << "Unsupported origin type" << variantValue;
                            delete action;
                            qDeleteAll(actions);
                            QCoreApplication::exit(1);
                            return;
                        }

                        // e.g. -org-a11y-atspi-accessible-2147483803
                        const auto elementId = element.mid(element.lastIndexOf(QLatin1Char('-')) + 1);

                        // WARNING
                        // Depends on
                        // plasma-wayland-protocols
                        // kwayland
                        // kwin
                        // plasma-integration

                        auto rect = geometryResolver.globalGeometryFor(elementId, hash.value(QStringLiteral("pid")).toUInt());
                        if (const auto screen = hash.value(QStringLiteral("screen")).toList(); rect.isEmpty() && screen.size() == 4) {
                            qWarning() << "Falling back to at-spi screen coordinates for accessible" << elementId;
                            rect = QRect(screen.at(0).toInt(), screen.at(1).toInt(), screen.at(2).toInt(), screen.at(3).toInt());
                        }
                        if (rect.isEmpty()) {
                            qWarning() << "Failed to resolve global coordinates for accessible" << elementId;
                            delete action;
                            qDeleteAll(actions);
                            QCoreApplication::exit(1);
                            return;
                        }

                        const auto origin = rect.center() + QPoint(x, y);
                        action->setPosition(origin, PointerAction::Origin::Viewport);
                    }
                }

                actions.emplace_back(action);
            }
            continue;
        } else if (inputType == QLatin1String("wheel")) {
            const QString id = jsonActionSet[QLatin1String("id")].toString(QStringLiteral("Default"));
            const auto wheelActions = jsonActionSet[QLatin1String("actions")].toArray();
            for (const auto &pointerAction : wheelActions) {
                const auto hash = pointerAction.toObject().toVariantHash();
                const auto duration = hash.value(QStringLiteral("duration")).value<ulong>();

                if (const QString actionType = hash.value(QStringLiteral("type")).toString(); actionType == QLatin1String("pause")) {
                    actions.emplace_back(new PauseAction(duration));
                    continue;
                } else {
                    const auto x = hash.value(QStringLiteral("x")).toInt();
                    const auto y = hash.value(QStringLiteral("y")).toInt();
                    const auto deltaX = hash.value(QStringLiteral("deltaX")).toInt();
                    const auto deltaY = hash.value(QStringLiteral("deltaY")).toInt();
                    actions.emplace_back(new WheelAction(id, QPoint(x, y), QPoint(deltaX, deltaY), duration));
                }
            }
        } else {
            qWarning() << "unsupported action type" << jsonActionSet;
            continue;
        }
    }

    for (auto action : actions) {
        action->perform();
    }
    qDeleteAll(actions);
    QCoreApplication::quit();
}

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);

    const auto actionFilePath = qGuiApp->arguments().at(1);
    QFile actionFile(actionFilePath);
    if (!actionFile.open(QFile::ReadOnly)) {
        qWarning() << "failed to open action file" << actionFilePath;
        return 1;
    }

    GeometryResolver geometryResolver;
    s_interface = new FakeInputInterface;

    // Wait until all interfaces are up and running so we can start processing.
    unsigned int waitingForReady = 0;
    const auto onReady = [&waitingForReady, &actionFile, &geometryResolver] {
        Q_ASSERT(waitingForReady > 0);
        waitingForReady--;
        if (waitingForReady == 0) {
            runActions(actionFile, geometryResolver);
        }
    };

    app.connect(&geometryResolver, &GeometryResolver::ready, &app, onReady, Qt::QueuedConnection);
    waitingForReady++;

    app.connect(s_interface, &FakeInputInterface::readyChanged, &app, onReady, Qt::QueuedConnection);
    waitingForReady++;

    return app.exec();
}

#include "main.moc"
