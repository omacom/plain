#pragma once

#include <QObject>
#include <QString>
#include <QTextBlock>
#include <QTextCursor>
#include <QVector>
#include <functional>
#include <optional>

class Document;
class Editing;

// Vim's keys, for those who have them in their fingers: off until asked for.
// Its modes, motions, operators and text objects do what Neovim's do. The
// window and the terminal hand it each key with where their cursor is, and
// then put the cursor where it says.
//
// Plain's own keys stay what they are in every mode, Ctrl+S and Ctrl+V too, so
// there's always a way to save and to get out. What Vim has on those is on
// another key here, or isn't here.
class Vim : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool on READ on WRITE setOn NOTIFY changed)
    // NORMAL, INSERT, VISUAL or V-LINE, which are the same in every language;
    // empty while it's off.
    Q_PROPERTY(QString mode READ mode NOTIFY changed)
    // What's been typed of a command so far: 2d
    Q_PROPERTY(QString typed READ typed NOTIFY changed)
    // The character the cursor is a block over, or -1 where it's a bar, and
    // what it is.
    Q_PROPERTY(int block READ block NOTIFY changed)
    Q_PROPERTY(QString under READ under NOTIFY changed)
    // Where the view's cursor goes. A selection takes in the character under
    // the block, so it can be one further than that.
    Q_PROPERTY(int anchor READ anchor NOTIFY changed)
    Q_PROPERTY(int position READ position NOTIFY changed)

public:
    Vim(Document *document, Editing *editing, QObject *parent = nullptr);

    bool on() const { return m_on; }
    void setOn(bool on);
    QString mode() const;
    QString typed() const;
    QString under() const;
    // Turned on as the window opens, it has no text yet.
    int block() const { return m_on && text() && m_mode != Mode::Insert ? m_cursor : -1; }
    int anchor() const { return m_shownAnchor; }
    int position() const { return m_shownPosition; }

    // False for a key that isn't Vim's: the view does with it what it always
    // does.
    Q_INVOKABLE bool key(int key, int modifiers, const QString &text, int anchor, int position);
    // The view's cursor went somewhere without it: a click, an arrow, a paste.
    Q_INVOKABLE void moved(int anchor, int position);
    // The first and last line on screen, for what goes by those.
    Q_INVOKABLE void shows(int first, int last);
    // Where ^ or ~ is a dead key, an input method makes it, which hands it to
    // the view as text to put in. Outside of Insert mode it's a key like others.
    Q_INVOKABLE void listen(QObject *view) { view->installEventFilter(this); }

    // What was looked for in the find bar, which n goes on to. With `go`, to
    // the first one from where / was pressed.
    Q_INVOKABLE void search(const QString &text, bool caseSensitive, bool go);
    // What's typed after a colon, and what's wrong with it, if anything is.
    Q_INVOKABLE void command(const QString &line);
    Q_INVOKABLE QString problemWith(const QString &line) const;
    // What the clipboard has, for the p that asked for it. A terminal can take
    // a while to say: then it's only put if nothing's been done since.
    void paste(QString text);

signals:
    void changed();
    void composed(const QString &text);  // for the view to hand over as a key
    // What the view does for it.
    void findRequested();
    void searched(const QString &text);  // by * or #, for the find bar to have
    void commandRequested();
    void saveRequested();
    void closeRequested();
    void saveAndCloseRequested(bool unmodified);  // also when there's nothing to save
    void discardRequested();
    void pasteRequested();
    void scrollRequested(int lines);
    void placeRequested(double share);   // the cursor's line, at the top is 0
    void copied(const QString &text);

protected:
    bool eventFilter(QObject *view, QEvent *event) override;

private:
    enum class Mode { Normal, Insert, Visual, Lines };
    enum class Parsed { Partly, Fully, Wrong };

    // 2"+d3w is {'+', 6, "d", "w"}.
    struct Command {
        QChar store;
        int count = 0;     // none, if 0
        QString operation;
        QString name;      // a motion, a text object, or what it does
        QString argument;  // what f looks for, or r puts: a character
        bool lines = false;  // dd
    };
    // A p, for as long as it waits for what was copied elsewhere.
    struct Asked {
        Command command;
        int from = 0;         // the cursor, or what it goes over
        int to = 0;
        bool over = false;
        bool lines = false;   // whole ones
        int revision = 0;     // of the text then
    };
    // Where a motion goes, or what a text object is.
    struct Target {
        enum Kind { Before, On, Lines };  // whether it takes the character it ends at
        int from = 0;
        int to = 0;
        Kind kind = Before;
        int column = -1;  // to keep to after it, if not the one it's in
    };
    struct Store {
        QString text;
        bool lines = false;
    };
    // The last change, for a period.
    struct Change {
        Command command;
        QString text;     // what was typed in it
        Mode mode = Mode::Normal;
        int lines = 0;    // how much was selected
        int columns = 0;
    };
    // What's typed until Escape.
    struct Session {
        int steps = 0;    // how many could be undone before it,
        int cursor = 0;   // and where the cursor was
        int from = 0;
        int to = 0;
        int count = 1;
        bool opened = false;    // with a line of its own
        bool indented = false;  // for it, so it goes again if nothing's typed
    };

    QTextDocument *text() const;
    QTextBlock lastLine() const;
    int end() const;
    int startOf(int position) const;
    int endOf(int position) const;
    int firstText(int position) const;
    QChar at(int position) const;
    int whole(int position) const;
    int next(int position) const;
    int previous(int position) const;
    int kind(int position, bool big) const;
    bool isEmptyLine(int position) const;
    int columnOf(int position) const;
    int positionAt(const QTextBlock &line, int column, bool past) const;
    int settled(int position) const;

    static Parsed parse(const QString &typed, bool selecting, Command *command);
    void feed(const QString &typed);
    void run(const Command &command);
    void runSelecting(const Command &command);
    bool runPlain(const Command &command);
    void operate(const Command &command, Target target);
    void repeat(int count);

    bool travel(const Command &command, Target *target);
    bool object(const Command &command, Target *target) const;
    bool quoted(QChar quote, bool around, Target *target) const;
    bool bracketed(QChar open, QChar close, int count, bool around, Target *target) const;
    int wordAfter(int position, bool big) const;
    int wordBefore(int position, bool big) const;
    int wordEnd(int position, bool big, bool stay) const;
    int wordEndBefore(int position, bool big) const;
    int find(int position, const QString &what, bool forward, bool till, int count, bool again) const;
    int partner(int position) const;
    int paragraph(int position, bool forward, int count, bool *last) const;
    int match(int from, bool backward) const;

    void keep(const Command &command, const QString &text, bool lines, bool yanked);
    QString between(int from, int to) const;
    int removeLines(int first, int last);
    static int within(int times, qsizetype size);
    bool ask(const Asked &put);
    void put(const Command &command, Store what);
    void putOver(const Command &command, Store what, int from, int to, bool lines);
    void join(int from, int lines);
    int write(int from, int to, const QString &now);
    void change(int from, int to, const std::function<QString(const QString &)> &with);
    void undo(int times, bool redo);
    void halfPage(int direction, double share);

    void insert(int position, int count);
    void group(int steps, int cursor);
    void leaveInsert();
    void separate();
    void typedInto(int from, int removed, int added);
    void select(Mode mode, int anchor, int cursor);
    void go(int position, int column = -1);
    void show();
    bool escape();

    Document *m_document;
    Editing *m_editing;
    bool m_on = false;
    bool m_busy = false;
    Mode m_mode = Mode::Normal;
    QString m_typed;

    int m_cursor = 0;
    int m_anchor = 0;
    int m_column = 0;  // moving up and down keeps to it, across shorter lines
    int m_shownAnchor = 0;
    int m_shownPosition = 0;
    int m_firstShown = 1;
    int m_lastShown = 1;

    Store m_store;
    std::optional<Asked> m_asked;
    Change m_last;
    bool m_repeating = false;
    Session m_session;
    QMetaObject::Connection m_watching;
    // What a command changed, by how many steps could be undone before and
    // after it: they're undone together, and the cursor goes back to where it
    // was.
    struct Group {
        int from = 0;
        int to = 0;
        int cursor = 0;
    };
    QVector<Group> m_groups;

    QString m_sought;  // by f or t, for ; and ,
    bool m_soughtForward = true;
    bool m_soughtTill = false;
    QString m_search;
    bool m_searchCase = false;
    bool m_searchWord = false;
    bool m_searchBackward = false;
    bool m_seeksBackward = false;  // what ? asks for, until it's found something
    int m_searchFrom = 0;
};
