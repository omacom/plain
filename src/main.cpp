// plain — Omarchy's text editor for config files: conventional keys, the
// theme's colors, and saves that never damage a file.

#include <QDir>
#include <QFileInfo>
#include <QFont>
#include <QGuiApplication>
#include <QIcon>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QUrl>
#include <clocale>
#include <cstdio>
#include <functional>
#include <langinfo.h>

#include "arguments.h"
#include "document.h"
#include "editing.h"
#include "filetree.h"
#include "launcher.h"
#include "portalfilepicker.h"
#include "terminal.h"
#include "theme.h"
#include "touchpadmomentum.h"
#include "translator.h"
#include "tui.h"

static const char *Usage = "usage: plain [--tui] [+LINE] [--] [FILE | FOLDER]\n";

// Where Plain opens: a window, or the terminal it was started in. Over SSH a
// window would be on another machine's screen, if it has one, so the terminal
// comes first there; elsewhere it's for want of a display, as on a TTY.
enum class Place { Window, Terminal, Nowhere };

static Place placeFor(bool tui) {
    const bool display = !qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY") || !qEnvironmentVariableIsEmpty("DISPLAY");
    const bool remote = !qEnvironmentVariableIsEmpty("SSH_CONNECTION") || !qEnvironmentVariableIsEmpty("SSH_TTY");
    // A platform that needs no display, like offscreen, was asked for by name;
    // Omarchy's session sets the others for every app.
    const QByteArray platform = qgetenv("QT_QPA_PLATFORM");
    const bool chosen = !platform.isEmpty() && !platform.startsWith("wayland") && !platform.startsWith("xcb");
    if ((tui || (!chosen && (remote || !display))) && Terminal::available())
        return Place::Terminal;
    return !tui && (display || chosen) ? Place::Window : Place::Nowhere;
}

// The screen is Plain's own for as long as it's open; what Qt has to say
// meanwhile would be written all over it, so it's kept for after.
static QByteArray heldMessages;

static int runInTerminal(QGuiApplication &app, Tui &tui, const std::function<void()> &start) {
    Terminal terminal;
    if (!terminal.open()) {
        fputs("plain: can't open the terminal\n", stderr);
        return 1;
    }
    qInstallMessageHandler([](QtMsgType, const QMessageLogContext &, const QString &message) {
        heldMessages += message.toLocal8Bit() + '\n';
    });
    QObject::connect(&tui, &Tui::output, &terminal, &Terminal::write);
    QObject::connect(&terminal, &Terminal::received, &tui, &Tui::input);
    QObject::connect(&terminal, &Terminal::resized, &tui, &Tui::resize);
    QObject::connect(&tui, &Tui::closed, &app, &QCoreApplication::quit);
    // Not an ordinary close: git, say, shouldn't go on with the message.
    QObject::connect(&terminal, &Terminal::lost, &app, [&app] { app.exit(1); });
    tui.setErase(terminal.erase());
    tui.resize(terminal.size());
    start();
    const int code = app.exec();
    terminal.close(tui.answering());
    qInstallMessageHandler(nullptr);
    fputs(heldMessages.constData(), stderr);
    return code;
}

int main(int argc, char *argv[]) {
    QStringList given;
    for (int i = 0; i < argc; ++i)
        given << QString::fromLocal8Bit(argv[i]);
    // Without a display Qt aborts in the constructor, before --help or
    // --version can answer; offscreen lets them, and is all the terminal needs.
    const Place place = placeFor(Arguments::parse(given).tui);
    if (place != Place::Window) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
        // SSH brings along the locale of the other end, which many a server
        // hasn't got. Qt settles on this one then, but with a page about it.
        if (!setlocale(LC_ALL, "") || qstrcmp(nl_langinfo(CODESET), "UTF-8") != 0)
            qputenv("LC_ALL", "C.UTF-8");
    }

    // Plain sets its own style, fonts and colors; the session's platform theme
    // (qtengine on Omarchy) would only add QtWidgets, KF6 and a portal read.
    qputenv("QT_QPA_PLATFORMTHEME", "generic");

    // Matches the window to plain.desktop. Set before QGuiApplication so Qt
    // registers that name with the host portal when its desktop services start.
    QGuiApplication::setDesktopFileName("plain");
    QGuiApplication app(argc, argv);
    app.setApplicationName("plain");
    app.setApplicationVersion(PLAIN_VERSION);

    const Arguments arguments = Arguments::parse(app.arguments());
    if (arguments.help) {
        fputs(Usage, stdout);
        return 0;
    }
    if (arguments.version) {
        printf("plain %s\n", qPrintable(app.applicationVersion()));
        return 0;
    }
    if (!arguments.error.isEmpty()) {
        fprintf(stderr, "plain: %s\n%s", qPrintable(arguments.error), Usage);
        return 1;
    }
    if (place == Place::Nowhere) {
        fputs(arguments.tui ? "plain: no terminal to open in\n"
                            : "plain: no display to open a window on, and no terminal to open in\n", stderr);
        return 1;
    }

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    Document document;
    document.setTheme(&theme);
    Editing editing(&document);
    FileTree files;

    // A folder opens in the sidebar, with no file open yet.
    QString startPath = arguments.path, startFolder;
    if (!startPath.isEmpty() && QFileInfo(startPath).isDir()) {
        startFolder = Document::cleanPath(startPath);
        startPath.clear();
    }

    if (place == Place::Terminal) {
        Tui tui(&theme, &document, &editing, &files);
        QObject::connect(&translator, &Translator::changed, &tui, &Tui::refresh);
        return runInTerminal(app, tui, [&] { tui.start(startPath, startFolder, arguments.line); });
    }

    app.setWindowIcon(QIcon::fromTheme("plain"));

    // Omarchy points fontconfig's monospace at the font picked in its menu,
    // so asking for "monospace" follows the user's choice.
    QFont font("monospace");
    font.setStyleHint(QFont::Monospace);
    app.setFont(font);
    QQuickStyle::setStyle("Material");
    qmlRegisterType<TouchpadMomentum>("Plain", 1, 0, "TouchpadMomentum");
    PortalFilePicker picker;
    Launcher launcher;

    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("doc", &document);
    engine.rootContext()->setContextProperty("editing", &editing);
    engine.rootContext()->setContextProperty("picker", &picker);
    engine.rootContext()->setContextProperty("files", &files);
    engine.rootContext()->setContextProperty("launcher", &launcher);
    engine.rootContext()->setContextProperty("startPath", startPath);
    engine.rootContext()->setContextProperty("startFolder", startFolder);
    engine.rootContext()->setContextProperty("homePath", QDir::homePath());
    engine.rootContext()->setContextProperty("startLine", arguments.line);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    return app.exec();
}
