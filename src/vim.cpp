#include "vim.h"

#include "document.h"
#include "editing.h"

#include <QInputMethodEvent>
#include <QRegularExpression>
#include <QTextBoundaryFinder>
#include <QTextDocument>
#include <QTextLayout>
#include <functional>

namespace {
constexpr int Rest = 1 << 30;  // the column $ keeps to: the last of any line
constexpr int TabWidth = 4;    // as both views draw it

// A key without a character of its own, as one that does the same. Home is 0,
// but not a digit after another.
QString spelled(int key) {
    switch (key) {
    case Qt::Key_Left: return "h";
    case Qt::Key_Down: return "j";
    case Qt::Key_Up: return "k";
    case Qt::Key_Right: return "l";
    case Qt::Key_Home: return "\x01";
    case Qt::Key_End: return "$";
    case Qt::Key_Return:
    case Qt::Key_Enter: return "\r";
    case Qt::Key_Backspace: return "\b";
    case Qt::Key_Delete: return "x";
    case Qt::Key_Insert: return "i";
    default: return {};
    }
}

bool isOperator(const QString &name) {
    static const QStringList all{"d", "c", "y", ">", "<", "gu", "gU", "g~", "gc"};
    return all.contains(name);
}

bool isMotion(const QString &name) {
    static const QStringList all{"h", "j", "k", "l", " ", "\b", "\r", "+", "-", "_", "0", "\x01", "^", "$", "g_", "|",
                                 "w", "W", "b", "B", "e", "E", "ge", "gE", "f", "F", "t", "T", ";", ",", "G", "gg",
                                 "{", "}", "%", "n", "N", "*", "#", "H", "M", "L"};
    return all.contains(name);
}

// What the closing one of a pair, or a name for it, stands for.
QPair<QChar, QChar> pairOf(QChar name) {
    static const QString names = "()b[]]{}B<><", open = "((([[[{{{<<<", close = ")))]]]}}}>>>";
    const qsizetype i = names.indexOf(name);
    return i < 0 ? QPair<QChar, QChar>() : QPair<QChar, QChar>(open.at(i), close.at(i));
}
}

Vim::Vim(Document *document, Editing *editing, QObject *parent)
    : QObject(parent), m_document(document), m_editing(editing) {
    // Another file starts at its top in Normal mode, with what was yanked in
    // the one before still at hand. A save is no other file: it can be undone
    // past.
    connect(document, &Document::fileChanged, this, [this] {
        if (!text() || text()->isUndoAvailable() || text()->isRedoAvailable())
            return;
        disconnect(m_watching);
        m_mode = Mode::Normal;
        m_typed.clear();
        m_groups.clear();
        go(0);
        emit changed();
    });
}

void Vim::setOn(bool on) {
    if (on == m_on)
        return;
    disconnect(m_watching);
    m_on = on;
    m_mode = Mode::Normal;
    m_typed.clear();
    // The view says where its cursor is.
    m_cursor = 0;
    m_shownAnchor = m_shownPosition = -1;
    emit changed();
}

QString Vim::mode() const {
    return !m_on ? QString() : m_mode == Mode::Insert ? "INSERT" : m_mode == Mode::Visual ? "VISUAL"
         : m_mode == Mode::Lines ? "V-LINE" : "NORMAL";
}

QString Vim::typed() const {
    QString typed = m_typed;
    return typed.removeIf([](QChar c) { return !c.isPrint(); });
}

QString Vim::under() const {
    const QString under = block() < 0 ? QString() : between(m_cursor, next(m_cursor));
    return under == "\n" || under == "\t" ? QString() : under;
}

// The text. Positions count its characters, with one between two lines, where
// Vim has the end of a line.

QTextDocument *Vim::text() const { return m_document->textDocument(); }

// The empty one after a file's final newline is no line to Vim: G is the last
// one with something on it, and adding a line there keeps that newline last.
QTextBlock Vim::lastLine() const {
    const QTextBlock last = text()->lastBlock();
    return last.length() == 1 && last.previous().isValid() ? last.previous() : last;
}

int Vim::end() const { return endOf(lastLine().position()); }
int Vim::startOf(int position) const { return text()->findBlock(position).position(); }
int Vim::endOf(int position) const {
    const QTextBlock line = text()->findBlock(position);
    return line.position() + line.length() - 1;
}

int Vim::firstText(int position) const {
    const QTextBlock line = text()->findBlock(position);
    const QString words = line.text();
    int i = 0;
    while (i < words.size() && words.at(i).isSpace())
        ++i;
    return line.position() + i;
}

QChar Vim::at(int position) const {
    const QChar c = text()->characterAt(position);
    return c == QChar::ParagraphSeparator || c.isNull() ? QChar('\n') : c;
}

// The start of the character that's here. One can take several to write, as an
// emoji does or a letter with its accent apart, and never comes apart itself.
int Vim::whole(int position) const {
    if (text()->characterAt(position).unicode() < 0x300)
        return position;
    const QTextBlock line = text()->findBlock(position);
    const int at = position - line.position();
    return line.layout()->isValidCursorPosition(at) ? position : line.position() + line.layout()->previousCursorPosition(at);
}
int Vim::next(int position) const {
    QTextCursor cursor(text());
    cursor.setPosition(position);
    cursor.movePosition(QTextCursor::NextCharacter);
    return cursor.position();
}
int Vim::previous(int position) const {
    QTextCursor cursor(text());
    cursor.setPosition(position);
    cursor.movePosition(QTextCursor::PreviousCharacter);
    return cursor.position();
}

// 0 is space, as the end of a line is. Letters, digits and _ make words, and
// so does a run of anything else; big ones are only told apart by space.
int Vim::kind(int position, bool big) const {
    const QChar c = at(whole(position));
    return c.isSpace() ? 0 : big || c.isLetterOrNumber() || c == '_' || c.isMark() || c.isSurrogate() ? 2 : 1;
}

bool Vim::isEmptyLine(int position) const { return at(position) == '\n' && startOf(position) == position; }

int Vim::columnOf(int position) const {
    const QTextBlock line = text()->findBlock(position);
    const QString before = line.text().left(position - line.position());
    int column = 0;
    for (const QChar c : before)
        column += c == '\t' ? TabWidth - column % TabWidth : 1;
    return column;
}

// On a line, at a column or the last one before it; `past` lets it be past the
// last character.
int Vim::positionAt(const QTextBlock &line, int column, bool past) const {
    const QString words = line.text();
    int i = 0;
    for (int width = 0; i < words.size(); ++i) {
        width += words.at(i) == '\t' ? TabWidth - width % TabWidth : 1;
        if (width > column)
            break;
    }
    const int position = whole(line.position() + i);
    return past ? position : settled(position);
}

// Normal mode is on a character, so never past a line's last, nor on the empty
// line after the last newline.
int Vim::settled(int position) const {
    position = qMin(position, end());
    return at(position) == '\n' && startOf(position) < position ? previous(position) : position;
}

// Keys.

bool Vim::key(int key, int modifiers, const QString &text, int anchor, int position) {
    if (!m_on || !this->text())
        return false;
    moved(anchor, position);
    const bool control = modifiers & Qt::ControlModifier, others = modifiers & (Qt::AltModifier | Qt::MetaModifier);
    if (key == Qt::Key_Escape || (control && !others && key == Qt::Key_BracketLeft))
        return escape();
    if (m_mode == Mode::Insert || others)
        return false;

    if (control) {
        if (key == Qt::Key_D || key == Qt::Key_U) {
            halfPage(key == Qt::Key_D ? 1 : -1, .5);
        } else if (key == Qt::Key_R && m_mode == Mode::Normal) {
            Command redo;
            redo.count = m_typed.toInt();
            redo.name = "redo";
            m_typed.clear();
            run(redo);
        } else {
            return false;
        }
        show();
        return true;
    }

    const bool selecting = m_mode != Mode::Normal;
    if (key == Qt::Key_PageUp || key == Qt::Key_PageDown) {
        if (!selecting && m_typed.isEmpty())
            return false;
        halfPage(key == Qt::Key_PageDown ? 1 : -1, 1);
        show();
        return true;
    }
    // On their own the arrows are the view's, which goes by the rows it shows
    // and selects with Shift.
    const bool arrow = key == Qt::Key_Left || key == Qt::Key_Right || key == Qt::Key_Up || key == Qt::Key_Down
                       || key == Qt::Key_Home || key == Qt::Key_End;
    if (arrow && !selecting && m_typed.isEmpty())
        return false;
    // Takes back a digit.
    if (key == Qt::Key_Delete && !m_typed.isEmpty() && m_typed.back().isDigit() && !selecting) {
        m_typed.chop(1);
        show();
        return true;
    }
    QString typed = spelled(key);
    if (typed.isEmpty())
        typed = text;
    if (typed.isEmpty() || (typed.at(0).unicode() < 32 && spelled(key).isEmpty()))
        // Tab would type itself; over a selection it's Plain's own.
        return (key == Qt::Key_Tab || key == Qt::Key_Backtab) && !selecting;
    feed(typed);
    show();
    return true;
}

bool Vim::eventFilter(QObject *view, QEvent *event) {
    if (event->type() != QEvent::InputMethod || block() < 0)
        return QObject::eventFilter(view, event);
    if (const QString text = static_cast<QInputMethodEvent *>(event)->commitString(); !text.isEmpty())
        emit composed(text);
    event->accept();
    return true;
}

bool Vim::escape() {
    if (m_mode == Mode::Insert) {
        leaveInsert();
    } else if (m_mode != Mode::Normal) {
        m_mode = Mode::Normal;
        go(m_cursor, m_column);
    } else if (m_typed.isEmpty()) {
        return false;
    }
    m_typed.clear();
    show();
    return true;
}

void Vim::moved(int anchor, int position) {
    if (!m_on || !text() || m_busy || (anchor == m_shownAnchor && position == m_shownPosition))
        return;
    m_shownAnchor = anchor;
    m_shownPosition = position;
    if (m_mode == Mode::Insert) {
        m_cursor = position;
        return;
    }
    // A selection made some other way is Visual mode's, with its last
    // character the one the cursor is on.
    m_typed.clear();
    if (anchor != position) {
        m_mode = Mode::Visual;
        m_anchor = anchor < position ? anchor : previous(anchor);
        m_cursor = anchor < position ? previous(position) : position;
    } else {
        m_mode = Mode::Normal;
        // Below the last line is on it, in the column it was in.
        const bool below = position > end();
        m_cursor = m_shownAnchor = m_shownPosition = below ? positionAt(lastLine(), m_column, false) : settled(position);
        if (below) {
            emit changed();
            return;
        }
    }
    m_column = columnOf(m_cursor);
    emit changed();
}

void Vim::shows(int first, int last) {
    m_firstShown = first;
    m_lastShown = qMax(first, last);
}

// What's typed is read from its start each time, until it's a whole command.
void Vim::feed(const QString &typed) {
    m_typed += typed;
    Command command;
    const Parsed parsed = parse(m_typed, m_mode != Mode::Normal, &command);
    if (parsed == Parsed::Partly)
        return;
    m_typed.clear();
    if (parsed == Parsed::Fully)
        run(command);
}

Vim::Parsed Vim::parse(const QString &typed, bool selecting, Command *command) {
    qsizetype i = 0;
    const auto count = [&] {
        int number = 0;
        if (i < typed.size() && typed.at(i) != '0')
            while (i < typed.size() && typed.at(i) >= '0' && typed.at(i) <= '9')
                number = qMin(number * 10 + typed.at(i++).digitValue(), 99999);
        if (number > 0)
            command->count = int(qMin(qint64(qMax(1, command->count)) * number, qint64(99999)));
    };
    // One character, or two after a g, a z or a Z.
    const auto name = [&](QString *name) {
        const int size = i < typed.size() && QStringView(u"gzZ").contains(typed.at(i)) ? 2 : 1;
        *name = typed.mid(i, size);
        i += size;
        return name->size() == size;
    };

    count();
    if (i < typed.size() && typed.at(i) == '"') {
        if (i + 1 == typed.size())
            return Parsed::Partly;
        command->store = typed.at(i + 1);
        i += 2;
        count();
    }
    if (!name(&command->name))
        return Parsed::Partly;
    if (!selecting && isOperator(command->name)) {
        command->operation = command->name;
        count();
        if (!name(&command->name))
            return Parsed::Partly;
        // Twice is the line it's on, and gUU will do for gUgU.
        const QString &operation = command->operation;
        if (command->name == operation || (operation.size() == 2 && command->name == operation.last(1))) {
            command->lines = true;
            return Parsed::Fully;
        }
    }
    // Inside of, or around.
    if ((selecting || !command->operation.isEmpty()) && (command->name == "i" || command->name == "a")) {
        if (i == typed.size())
            return Parsed::Partly;
        command->argument = typed.mid(i);
        return QStringLiteral("wWp\"'`").contains(command->argument) || !pairOf(typed.at(i)).first.isNull() ? Parsed::Fully
                                                                                                          : Parsed::Wrong;
    }
    static const QStringList wants{"f", "F", "t", "T", "r"};
    if (wants.contains(command->name)) {
        if (i == typed.size())
            return Parsed::Partly;
        command->argument = typed.mid(i);
    }
    if (isMotion(command->name))
        return Parsed::Fully;
    if (!command->operation.isEmpty())
        return Parsed::Wrong;
    static const QStringList both{"/", "?", ":", "zz", "zt", "zb", "ZZ", "ZQ", "p", "P", "v", "V", "J", "~", "r"};
    static const QStringList normal{"i", "I", "a", "A", "o", "O", "x", "X", "s", "S", "D", "C", "Y", "u", "."};
    static const QStringList visual{"o", "x", "X", "s", "S", "D", "C", "Y", "R", "u", "U"};
    return both.contains(command->name) || (selecting ? visual.contains(command->name) || isOperator(command->name)
                                                      : normal.contains(command->name))
        ? Parsed::Fully : Parsed::Wrong;
}

void Vim::run(const Command &command) {
    const bool was = std::exchange(m_busy, true);
    // One that others are part of is the one that's undone.
    if (!was)
        m_session = {text()->availableUndoSteps(), m_cursor};
    const Session before = m_session;
    if (!runPlain(command)) {
        if (m_mode != Mode::Normal) {
            runSelecting(command);
        } else {
            Target target;
            if (command.lines) {
                // As many as there are, if there's another to begin with.
                Command down = command;
                down.name = "_";
                if (travel(down, &target))
                    operate(command, target);
            } else if (command.name == "i" || command.name == "a" ? object(command, &target) : travel(command, &target)) {
                if (command.operation.isEmpty())
                    go(target.to, target.column);
                else
                    operate(command, target);
            }
        }
    }
    if (!was && m_mode != Mode::Insert && command.name != "u" && command.name != "redo")
        group(before.steps, before.cursor);
    m_busy = was;
}

// What isn't about a stretch of text, or is short for something that is.
bool Vim::runPlain(const Command &command) {
    const QString &name = command.name;
    const bool selecting = m_mode != Mode::Normal, editable = m_document->editable();
    if (!command.operation.isEmpty())
        return false;
    const auto as = [&](const char *operation, const char *motion) {
        Command other = command;
        other.operation = operation;
        other.name = motion;
        run(other);
    };

    if (name == "/" || name == "?") {
        m_seeksBackward = name == "?";
        m_searchFrom = m_cursor;
        emit findRequested();
    } else if (name == ":") {
        emit commandRequested();
    } else if (name == "ZZ") {
        emit saveAndCloseRequested(false);
    } else if (name == "ZQ") {
        emit discardRequested();
    } else if (name == "zz" || name == "zt" || name == "zb") {
        emit placeRequested(name == "zz" ? .5 : name == "zt" ? 0 : 1);
    } else if (name == "v" || name == "V") {
        const Mode mode = name == "v" ? Mode::Visual : Mode::Lines;
        if (m_mode == mode) {
            m_mode = Mode::Normal;
            go(m_cursor, m_column);
        } else {
            select(mode, selecting ? m_anchor : m_cursor, m_cursor);
        }
    } else if (selecting) {
        return false;
    } else if (name == "u" || name == "redo") {
        if (editable)
            undo(qMax(1, command.count), name == "redo");
    } else if (name == "Y") {
        as("y", "$");
    } else if (name == "." && editable) {
        repeat(command.count);
    } else if (isMotion(name)) {
        return false;
    } else if (!editable) {
        return true;
    } else if (name == "x" || name == "X") {
        as("d", name == "x" ? "l" : "h");
    } else if (name == "D" || name == "C") {
        as(name == "D" ? "d" : "c", "$");
    } else if (name == "s") {
        as("c", "l");
    } else if (name == "S") {
        Command other = command;
        other.operation = other.name = "c";
        other.lines = true;
        run(other);
    } else if (name == "p" || name == "P") {
        if (!ask({command, m_cursor, m_cursor}))
            put(command, m_store);
        m_last = {command, {}};
    } else if (name == "J") {
        const int first = text()->findBlock(m_cursor).blockNumber(), lines = qMax(2, command.count);
        if (first < lastLine().blockNumber()) {
            join(m_cursor, qMin(lines, lastLine().blockNumber() - first + 1));
            m_last = {command, {}};
        }
    } else if (name == "~" || name == "r") {
        const int stop = endOf(m_cursor);
        int to = m_cursor, times = qMax(1, command.count);
        for (; times > 0 && to < stop; --times)
            to = next(to);
        // r does all it was asked, or nothing.
        if (to == m_cursor || (name == "r" && times > 0))
            return true;
        if (name == "~") {
            change(m_cursor, to, [](const QString &was) {
                QString now;
                for (const QChar c : was)
                    now += c.isUpper() ? c.toLower() : c.toUpper();
                return now;
            });
            go(settled(to));
        } else if (command.argument == "\r") {
            const QString after = between(to, stop).trimmed(), indent = between(startOf(m_cursor), firstText(m_cursor));
            const int from = m_cursor;
            int words = to;
            while (words < stop && at(words).isSpace())
                ++words;
            change(from, words, [&](const QString &) { return '\n' + (after.isEmpty() ? QString() : indent); });
            const int broken = from + 1 + (after.isEmpty() ? 0 : int(indent.size()));
            go(broken > startOf(broken) ? broken - 1 : broken);
        } else {
            const int from = m_cursor, last = int(command.argument.size()) * (qMax(1, command.count) - 1);
            change(from, to, [&](const QString &) { return command.argument.repeated(qMax(1, command.count)); });
            go(from + last);
        }
        m_last = {command, {}};
    } else {
        // Typing.
        const int times = qMax(1, command.count);
        const bool below = name == "o";
        m_last = {command, {}};
        if (below || name == "O") {
            const int line = startOf(m_cursor);
            const QString indent = between(line, firstText(m_cursor));
            const int at = below ? endOf(m_cursor) : line, stop = write(at, at, below ? "\n" + indent : indent + "\n");
            insert(below ? stop : line + int(indent.size()), times);
            m_session.opened = true;
            m_session.indented = !indent.isEmpty();
        } else {
            insert(name == "i" ? m_cursor : name == "I" ? firstText(m_cursor) : name == "A" ? endOf(m_cursor)
                   : at(m_cursor) == '\n' ? m_cursor : next(m_cursor), times);
        }
    }
    return true;
}

// Selecting: a motion or an object moves its end, and the rest is done to it.
void Vim::runSelecting(const Command &command) {
    QString name = command.name;
    Target target;
    if (name == "i" || name == "a") {
        // More than one character is gone on from: to the next word, or to the
        // brackets around it all.
        const int from = qMin(m_anchor, m_cursor), to = qMax(m_anchor, m_cursor), cursor = m_cursor;
        const bool more = from != to, outwards = !pairOf(command.argument.at(0)).first.isNull();
        Command object = command;
        object.count = qMax(1, command.count);
        for (m_cursor = !more ? cursor : outwards ? from : qMin(next(to), end());; ++object.count) {
            if (!this->object(object, &target) || (target.kind == Target::Before && target.to <= target.from)) {
                m_cursor = cursor;
                return;
            }
            if (target.kind == Target::Before)
                target.to = previous(target.to);
            if (!more || !outwards || target.from < from || target.to > to)
                break;
        }
        select(target.kind == Target::Lines ? Mode::Lines : Mode::Visual, more && !outwards ? from : target.from, target.to);
        m_column = columnOf(m_cursor);
        return;
    }
    if (isMotion(name)) {
        if (travel(command, &target)) {
            m_cursor = target.to;
            m_column = target.column >= 0 ? target.column : columnOf(m_cursor);
        }
        return;
    }
    if (name == "o") {
        std::swap(m_anchor, m_cursor);
        m_column = columnOf(m_cursor);
        return;
    }

    // Capitals are for whole lines, but for U and J.
    const bool lines = m_mode == Mode::Lines || QStringList{"X", "D", "S", "C", "R", "Y", "J", ">", "<", "gc"}.contains(name);
    int from = qMin(m_anchor, m_cursor), to = qMax(m_anchor, m_cursor);
    const int first = text()->findBlock(from).blockNumber(), last = text()->findBlock(to).blockNumber();
    // Whole lines leave the cursor where they start, unless that's where it is.
    const bool starts = m_mode == Mode::Lines || QStringList{"X", "D", "S", "C", "R", "Y"}.contains(name);
    const int column = m_column, top = starts ? qMin(startOf(m_anchor), m_cursor) : from;
    Change change{command, {}, lines ? Mode::Lines : Mode::Visual, last - first + 1,
                  first == last ? to - from + 1 : to - startOf(to) + 1};
    m_mode = Mode::Normal;
    if (!m_document->editable() && name != "y" && name != "Y") {
        go(m_cursor);
        return;
    }
    if (name == "p" || name == "P") {
        from = lines ? startOf(from) : from;
        to = lines ? endOf(to) : at(to) == '\n' && to < end() ? to + 1 : next(to);
        // Nothing goes until there's something to put there.
        go(from);
        if (!ask({command, from, to, true, lines}))
            putOver(command, m_store, from, to, lines);
        return;
    }
    if (name == "J") {
        m_cursor = top;
        join(from, qMax(2, last - first + 1));
    } else if (name == "~" || name == "u" || name == "U" || name == "r") {
        this->change(lines ? startOf(from) : from, lines ? endOf(to) : at(to) == '\n' ? to : next(to), [&](const QString &was) {
            QString now = name == "u" ? was.toLower() : name == "U" ? was.toUpper() : was;
            if (name == "~")
                for (QChar &c : now)
                    c = c.isUpper() ? c.toLower() : c.toUpper();
            if (name != "r")
                return now;
            now.clear();
            QTextBoundaryFinder characters(QTextBoundaryFinder::Grapheme, was);
            for (qsizetype i = 0; i < was.size(); i = characters.position()) {
                characters.toNextBoundary();
                now += was.at(i) == '\n' ? QString('\n') : command.argument;
            }
            return now;
        });
        go(name == "r" && change.mode == Mode::Lines ? startOf(from) : top);
    } else {
        Command other = command;
        other.operation = QStringList{"x", "X", "D"}.contains(name) ? "d" : QStringList{"s", "S", "C", "R"}.contains(name) ? "c"
                        : name == "Y" ? "y" : name;
        other.name = "v";
        m_cursor = top;
        m_column = column;
        operate(other, {from, to, lines ? Target::Lines : Target::On});
    }
    if (name != "y" && name != "Y") {
        change.text = m_last.text;
        m_last = change;
    }
}

// The operators, on what's between two places.
void Vim::operate(const Command &command, Target target) {
    const QString &operation = command.operation;
    const bool selected = command.name == "v";
    if (!m_document->editable() && operation != "y")
        return;
    if (operation != "y" && !selected)
        m_last = {command, m_repeating ? m_last.text : QString()};
    int from = whole(qMin(target.from, target.to)), to = qMax(target.from, target.to);
    if (whole(to) != to)
        to = next(whole(to));
    const auto lineOf = [this](int position) { return text()->findBlock(position).blockNumber(); };
    const int top = from;
    bool lines = target.kind == Target::Lines, shortened = false;
    if (target.kind == Target::On) {
        if (at(to) != '\n')
            to = next(to);
        else if (selected && to < end())
            ++to;  // a selection can take a line's end
    } else if (!lines && lineOf(from) != lineOf(to) && startOf(to) == to && command.name != " " && command.name != "\b") {
        // As far as the start of a line is as far as the end of the one before
        // it, and from the start of one that makes it whole lines.
        --to;
        lines = shortened = from <= firstText(from);
    }
    // So does deleting all there is on them.
    if (operation == "d" && !selected && !lines && lineOf(from) != lineOf(to) && from <= firstText(from)
        && between(to, endOf(to)).trimmed().isEmpty())
        lines = true;
    if (operation == "d" && !selected && !lines && from == to)
        return;
    const int first = lineOf(from), last = lineOf(to), column = target.column >= 0 ? target.column : m_column;

    if (operation == "y") {
        keep(command, lines ? between(startOf(from), endOf(to)) : between(from, to), lines, true);
        go(!lines ? from : selected ? m_cursor : top, lines && top == m_cursor ? m_column : -1);
    } else if (operation == "d") {
        keep(command, lines ? between(startOf(from), endOf(to)) : between(from, to), lines, false);
        if (lines) {
            const QTextBlock line = text()->findBlockByNumber(removeLines(first, last));
            if (shortened)
                go(settled(firstText(line.position())));
            else
                go(positionAt(line, m_column, false), m_column);
        } else {
            change(from, to, [](const QString &) { return QString(); });
            go(settled(from));
        }
    } else if (operation == "c") {
        keep(command, lines ? between(startOf(from), endOf(to)) : between(from, to), lines, false);
        // Whole lines leave one, with the first's indentation.
        const int start = lines ? firstText(from) : from;
        change(start, lines ? endOf(to) : to, [](const QString &) { return QString(); });
        insert(start, 1);
        m_session.indented = lines && startOf(start) < start;
    } else if (operation == ">" || operation == "<" || operation == "gc") {
        QTextCursor cursor(text());
        cursor.beginEditBlock();
        for (int times = selected && operation != "gc" ? qBound(1, command.count, 99) : 1; times > 0; --times) {
            const int start = text()->findBlockByNumber(first).position(), stop = endOf(text()->findBlockByNumber(last).position());
            if (operation == "gc")
                m_editing->toggleComment(start, stop);
            else if (operation == ">")
                m_editing->indent(start, stop);
            else
                m_editing->outdent(start, stop);
        }
        cursor.endEditBlock();
        go(positionAt(text()->findBlockByNumber(first), column, false), column);
    } else {
        change(lines ? startOf(from) : from, lines ? endOf(to) : to, [&](const QString &was) {
            QString now = operation == "gu" ? was.toLower() : operation == "gU" ? was.toUpper() : was;
            if (operation == "g~")
                for (QChar &c : now)
                    c = c.isUpper() ? c.toLower() : c.toUpper();
            return now;
        });
        go(!lines ? from : selected ? m_cursor : top);
    }
}

// The last change once more, here; with a count, that many instead.
void Vim::repeat(int count) {
    if (m_last.command.name.isEmpty())
        return;
    const Change change = m_last;
    Command command = change.command;
    if (count > 0)
        command.count = count;
    m_repeating = true;
    QTextCursor cursor(text());
    cursor.beginEditBlock();
    if (change.mode == Mode::Normal) {
        run(command);
    } else {
        // As much as was selected then.
        const QTextBlock line = text()->findBlockByNumber(qMin(text()->findBlock(m_cursor).blockNumber() + change.lines - 1,
                                                               lastLine().blockNumber()));
        const int stop = line.position() + line.length() - 1;
        const int to = change.lines == 1 ? m_cursor + change.columns - 1 : line.position() + change.columns - 1;
        select(change.mode, m_cursor, qBound(m_cursor, to, stop));
        run(command);
    }
    if (m_mode == Mode::Insert) {
        m_session.to = m_cursor = write(m_session.to, m_session.to, change.text);
        leaveInsert();
    }
    cursor.endEditBlock();
    m_repeating = false;
    m_last = change;
    m_last.command = command;
}

// Motions.

bool Vim::travel(const Command &command, Target *target) {
    const QString &name = command.name;
    const bool operating = !command.operation.isEmpty(), selecting = m_mode != Mode::Normal, past = operating || selecting;
    const int times = qMax(1, command.count), from = m_cursor;
    const QTextBlock line = text()->findBlock(from);
    const int first = line.blockNumber(), last = lastLine().blockNumber();
    // Where there's nothing to change, there's still a place to type.
    const bool typing = command.operation == "c";
    int to = from;
    *target = {from, from, Target::Before};
    // To a line, at the column that's kept to or at its first word.
    const auto toLine = [&](int number, bool word) {
        const QTextBlock line = text()->findBlockByNumber(qBound(0, number, last));
        target->to = word ? settled(firstText(line.position())) : positionAt(line, m_column, selecting);
        target->kind = Target::Lines;
        target->column = word ? -1 : m_column;
        return true;
    };
    const auto moves = [&](Target::Kind kind) {
        target->to = whole(to);
        target->kind = kind;
        return true;
    };
    // As many matches on. They come around again, which a large count needn't
    // go through more than once.
    const auto toMatch = [&](bool backward) {
        int first = -1;
        for (int i = 0, left = times; left > 0 && to >= 0; ++i) {
            to = match(backward ? to : to + 1, backward);
            --left;
            if (i == 0)
                first = to;
            else if (to == first)
                left %= i;
        }
        return to >= 0 && moves(Target::Before);
    };

    if (name == "h") {
        for (int i = 0; i < times && to > line.position(); ++i)
            to = previous(to);
        return (to != from || typing) && moves(Target::Before);
    }
    if (name == "l") {
        const int stop = past ? endOf(from) : settled(endOf(from));
        for (int i = 0; i < times && to < stop; ++i)
            to = next(to);
        return (to != from || typing) && moves(Target::Before);
    }
    if (name == " " || name == "\b") {
        // Over the ends of lines, which aren't stopped at.
        for (int i = 0; i < times; ++i) {
            if (name == " ") {
                if (to >= end())
                    break;
                to = next(to);
                if (!past && at(to) == '\n' && startOf(to) != to && to < end())
                    ++to;
            } else {
                if (to == 0)
                    break;
                to = previous(to);
                if (!past && at(to) == '\n' && startOf(to) != to)
                    to = previous(to);
            }
        }
        if (!past)
            to = settled(to);
        return (to != from || typing) && moves(Target::Before);
    }
    if (name == "j" || name == "k") {
        const int by = name == "j" ? times : -times;
        return (by > 0 ? first < last : first > 0) && toLine(first + by, false);
    }
    if (name == "\r" || name == "+")
        return first < last && toLine(first + times, true);
    if (name == "-")
        return first > 0 && toLine(first - times, true);
    // With a count these go down, which the last line doesn't.
    if ((name == "_" || name == "$" || name == "g_") && times > 1 && first == last)
        return false;
    // Yanking and what moves lines leave the cursor in its column.
    if (name == "_")
        return toLine(first + times - 1, !QStringList{"y", "d", "<", ">"}.contains(command.operation));
    if (name == "G")
        return toLine(command.count > 0 ? command.count - 1 : last, false);
    if (name == "gg")
        return toLine(times - 1, false);
    if (name == "H")
        return toLine(qMin(m_firstShown - 1 + times - 1, m_lastShown - 1), false);
    if (name == "M")
        return toLine((m_firstShown + qMin(m_lastShown, last + 1)) / 2 - 1, false);
    if (name == "L")
        return toLine(qMax(qMin(m_lastShown, last + 1) - 1 - (times - 1), m_firstShown - 1), false);
    if (name == "0" || name == "\x01") {
        to = line.position();
        return moves(Target::Before);
    }
    if (name == "^") {
        to = settled(firstText(from));
        return moves(Target::Before);
    }
    if (name == "$") {
        const QTextBlock there = text()->findBlockByNumber(qMin(first + times - 1, last));
        to = there.position() + there.length() - 1;
        // Selecting takes the line's end along.
        if (!selecting)
            to = settled(to);
        target->column = Rest;
        return moves(Target::On);
    }
    if (name == "g_") {
        const QTextBlock there = text()->findBlockByNumber(qMin(first + times - 1, last));
        to = there.position() + there.length() - 1;
        while (to > there.position() && at(to).isSpace())
            --to;
        if (operating)
            target->column = Rest;
        return moves(Target::On);
    }
    if (name == "|") {
        to = positionAt(line, times - 1, selecting);
        target->column = times - 1;
        return moves(Target::Before);
    }
    if (name == "w" || name == "W") {
        const bool big = name == "W";
        // cw is ce, but for on space: what's after the word isn't part of it.
        if (command.operation == "c" && kind(from, big) != 0) {
            for (int i = 0; i < times; ++i)
                to = wordEnd(to, big, i == 0);
            return moves(Target::On);
        }
        for (int i = 0; i < times; ++i) {
            const int before = to;
            to = wordAfter(to, big);
            // The last word it goes over ends with its line, not with the next;
            // an empty line is one by itself.
            if (operating && i == times - 1 && startOf(to) != startOf(before))
                to = at(before) == '\n' ? before + 1 : endOf(before);
        }
        if (!past)
            to = settled(to);
        return (to != from || typing) && moves(Target::Before);
    }
    if (name == "b" || name == "B") {
        for (int i = 0; i < times; ++i)
            to = wordBefore(to, name == "B");
        return to != from && moves(Target::Before);
    }
    if (name == "e" || name == "E") {
        for (int i = 0; i < times; ++i)
            to = wordEnd(to, name == "E", false);
        if (!past)
            to = settled(to);
        return (to != from || typing) && moves(Target::On);
    }
    if (name == "ge" || name == "gE") {
        for (int i = 0; i < times; ++i) {
            if (operating && to == 0 && isEmptyLine(0))
                return false;
            to = wordEndBefore(to, name == "gE");
        }
        return to != from && moves(Target::On);
    }
    if (name.size() == 1 && QStringView(u"fFtT;,").contains(name.at(0))) {
        const bool again = name == ";" || name == ",";
        if (!again) {
            m_sought = command.argument;
            m_soughtForward = name == "f" || name == "t";
            m_soughtTill = name.at(0).toLower() == 't';
        }
        const bool forward = m_soughtForward != (name == ",");
        to = m_sought.isEmpty() ? -1 : find(from, m_sought, forward, m_soughtTill, times, again);
        return to >= 0 && moves(forward ? Target::On : Target::Before);
    }
    if (name == "%") {
        if (command.count > 0)
            return command.count <= 100 && toLine((command.count * (last + 1) + 99) / 100 - 1, false);
        to = partner(from);
        return to >= 0 && moves(Target::On);
    }
    if (name == "{" || name == "}") {
        bool on = false;
        to = paragraph(from, name == "}", times, &on);
        return to >= 0 && moves(on ? Target::On : Target::Before);
    }
    if (name == "*" || name == "#") {
        // The word it's on, or the first after it on the line; without one, the
        // punctuation.
        const int stop = endOf(from);
        int start = from;
        while (start < stop && kind(start, false) != 2)
            ++start;
        m_searchWord = start < stop;
        for (start = m_searchWord ? start : from; start < stop && kind(start, false) == 0;)
            ++start;
        if (start == stop)
            return false;
        const int what = kind(start, false);
        while (start > line.position() && kind(start - 1, false) == what)
            --start;
        int after = start;
        while (after < stop && kind(after, false) == what)
            ++after;
        m_search = between(start, after);
        m_searchCase = false;
        m_searchBackward = name == "#";
        emit searched(m_search);
        to = start;
        return toMatch(m_searchBackward);
    }
    if (name == "n" || name == "N") {
        if (m_search.isEmpty()) {
            m_searchFrom = from;
            m_seeksBackward = false;
            if (!operating)
                emit findRequested();
            return false;
        }
        return toMatch(m_searchBackward != (name == "N"));
    }
    return false;
}

// Where the next word starts; an empty line is one too.
int Vim::wordAfter(int position, bool big) const {
    const int stop = end(), here = kind(position, big);
    int to = position;
    if (to >= stop)
        return to;
    if (here == 0)
        ++to;
    while (here != 0 && to < stop && kind(to, big) == here)
        ++to;
    while (to < stop && kind(to, big) == 0 && !isEmptyLine(to))
        ++to;
    return to;
}

int Vim::wordBefore(int position, bool big) const {
    int to = position;
    if (to == 0)
        return to;
    --to;
    while (to > 0 && kind(to, big) == 0 && !isEmptyLine(to))
        --to;
    const int here = kind(to, big);
    while (here != 0 && to > 0 && kind(to - 1, big) == here)
        --to;
    return to;
}

// Where this word ends, or with that behind it the next one's. `stay` is for
// one that's a single character already, which cw doesn't go on from.
int Vim::wordEnd(int position, bool big, bool stay) const {
    const int stop = end(), here = kind(position, big);
    int to = position;
    if (stay && here != 0 && (to + 1 > stop || kind(to + 1, big) != here))
        return to;
    if (to >= stop)
        return to;
    ++to;
    if (here == 0 || kind(to, big) != here)
        while (to < stop && kind(to, big) == 0)
            ++to;
    const int word = kind(to, big);
    while (to < stop && kind(to + 1, big) == word && word != 0)
        ++to;
    return to;
}

int Vim::wordEndBefore(int position, bool big) const {
    int to = position;
    const int here = kind(to, big);
    while (here != 0 && to > 0 && kind(to, big) == here)
        --to;
    if (here == 0 && to > 0)
        --to;
    while (to > 0 && kind(to, big) == 0 && !isEmptyLine(to))
        --to;
    return to;
}

// On its line only. Once more, a t doesn't stop where it already is.
int Vim::find(int position, const QString &what, bool forward, bool till, int count, bool again) const {
    const QTextBlock line = text()->findBlock(position);
    const QString words = line.text();
    const int start = line.position();
    qsizetype at = position - start;
    if (till && again && count == 1)
        at += forward ? 1 : -1;
    const auto apart = [&](qsizetype i) { return whole(start + int(i)) != start + int(i); };
    for (int i = 0; i < count; ++i) {
        do
            at = forward ? words.indexOf(what, at + 1) : at > 0 ? words.lastIndexOf(what, at - 1) : -1;
        while (at >= 0 && (apart(at) || apart(at + what.size())));
        if (at < 0)
            return -1;
    }
    const int found = start + int(at);
    return !till ? found : forward ? previous(found) : next(found);
}

// The other one of the pair that's here, or comes first after here on the line.
int Vim::partner(int position) const {
    static const QString brackets = "(){}[]";
    const int stop = endOf(position), last = end();
    while (position < stop && !brackets.contains(at(position)))
        ++position;
    const qsizetype which = position < stop ? brackets.indexOf(at(position)) : -1;
    if (which < 0)
        return -1;
    const QChar own = brackets.at(which), other = brackets.at(which ^ 1);
    const int by = which % 2 == 0 ? 1 : -1;
    int depth = 0;
    for (int i = position; i >= 0 && i <= last; i += by) {
        const QChar c = at(i);
        depth += c == own ? 1 : c == other ? -1 : 0;
        if (depth == 0)
            return i;
    }
    return -1;
}

// To an empty line, past any it starts on; with none left, to the text's end.
int Vim::paragraph(int position, bool forward, int count, bool *last) const {
    QTextBlock line = text()->findBlock(position);
    const QTextBlock stop = forward ? lastLine() : text()->firstBlock();
    for (int i = 0; i < count; ++i) {
        bool words = false;
        for (bool first = true;; first = false) {
            words |= line.length() > 1;
            if (!first && words && line.length() == 1)
                break;
            if (line == stop) {
                if (i < count - 1)
                    return -1;
                break;
            }
            line = forward ? line.next() : line.previous();
            if (!line.isValid())
                return -1;
        }
    }
    *last = forward && line == lastLine() && line.length() > 1;
    return *last ? settled(endOf(line.position())) : line.position();
}

int Vim::match(int from, bool backward) const {
    int first = -1;
    for (;;) {
        const QVariantList found = m_editing->find(m_search, from, backward, m_searchCase);
        if (found.isEmpty() || found.at(0).toInt() == first)
            return -1;
        const int start = found.at(0).toInt(), stop = found.at(1).toInt();
        if (!m_searchWord || ((start == 0 || kind(start - 1, false) != 2) && kind(stop, false) != 2))
            return start;
        if (first < 0)
            first = start;
        from = backward ? start : start + 1;
    }
}

// Text objects.

bool Vim::object(const Command &command, Target *target) const {
    const bool around = command.name == "a";
    const QChar what = command.argument.at(0);
    const int times = qMax(1, command.count);
    if (what == '"' || what == '\'' || what == '`')
        return quoted(what, around, target);
    if (const auto [open, close] = pairOf(what); !open.isNull())
        return bracketed(open, close, times, around, target);

    if (what == 'p') {
        // Lines that are alike in being blank, or not; around takes the blank
        // ones after them, or else before.
        const auto blank = [](const QTextBlock &line) { return line.text().trimmed().isEmpty(); };
        const int last = lastLine().blockNumber();
        int from = text()->findBlock(m_cursor).blockNumber(), to = from;
        const auto line = [this](int number) { return text()->findBlockByNumber(number); };
        const bool startsBlank = blank(line(from));
        while (from > 0 && blank(line(from - 1)) == startsBlank)
            --from;
        const auto over = [&](bool blanks) {
            const int before = to;
            while (to < last && blank(line(to + 1)) == blanks)
                ++to;
            return to > before;
        };
        over(startsBlank);
        bool blanks = startsBlank;
        for (int i = around ? 0 : 1; i < times; ++i) {
            if (!over(!blanks) && i > 0)
                return false;
            blanks = !blanks;
        }
        if (around && !startsBlank && to < last + 1 && !blank(line(to)))
            while (from > 0 && blank(line(from - 1)))
                --from;
        *target = {line(from).position(), line(to).position(), Target::Lines};
        return true;
    }

    // Words, and the space between them.
    const bool big = what == 'W';
    const int start = startOf(m_cursor), stop = endOf(m_cursor);
    int from = m_cursor, to = m_cursor;
    if (stop == start) {
        *target = {from, from, Target::Before};
        return true;
    }
    const auto run = [&] {
        const int here = kind(to, big);
        while (to < stop && kind(to, big) == here)
            ++to;
    };
    const bool space = kind(from, big) == 0;
    while (from > start && kind(from - 1, big) == kind(m_cursor, big))
        --from;
    for (int i = 0; i < times; ++i) {
        if (to >= stop)
            return false;
        run();
        if (around && to < stop && (space || kind(to, big) == 0))
            run();
        else if (around && !space && i == times - 1)
            // None after it: what's before it goes along, if that isn't the
            // indentation.
            for (int before = from; before > start && kind(before - 1, big) == 0;)
                if (--before > start && kind(before - 1, big) != 0)
                    from = before;
    }
    *target = {from, to, Target::Before};
    return true;
}

// Quotes come in pairs from the start of the line.
bool Vim::quoted(QChar quote, bool around, Target *target) const {
    const QTextBlock line = text()->findBlock(m_cursor);
    const QString words = line.text();
    const qsizetype here = m_cursor - line.position();
    const auto quoteFrom = [&](qsizetype i) {
        while (i < words.size() && words.at(i) != quote)
            i += words.at(i) == '\\' ? 2 : 1;
        return i < words.size() ? i : -1;
    };
    qsizetype open = quoteFrom(0), close = -1;
    while (open >= 0) {
        close = quoteFrom(open + 1);
        if (close < 0)
            return false;
        if (here <= close)
            break;
        open = quoteFrom(close + 1);
    }
    if (open < 0)
        return false;
    qsizetype from = open + 1, to = close;
    if (around) {
        from = open;
        to = close + 1;
        const qsizetype after = to;
        while (to < words.size() && words.at(to).isSpace())
            ++to;
        while (to == after && from > 0 && words.at(from - 1).isSpace())
            --from;
    }
    *target = {line.position() + int(from), line.position() + int(to), Target::Before};
    return true;
}

bool Vim::bracketed(QChar open, QChar close, int count, bool around, Target *target) const {
    // Out from here to one that isn't closed before here, or else ahead to one
    // that isn't closed after here. The indentation before a brace is as good.
    const int here = open == '{' ? qMax(m_cursor, qMin(firstText(m_cursor), endOf(m_cursor))) : m_cursor, last = end();
    const auto unclosed = [&](int i, int by) {
        for (int depth = 0; i >= 0 && i <= last; i += by) {
            const QChar c = at(i);
            if (c == open && depth-- == 0)
                return i;
            depth += c == close ? 1 : 0;
        }
        return -1;
    };
    int from = unclosed(at(here) == close ? here - 1 : here, -1);
    const int by = from < 0 ? 1 : -1;
    if (from < 0)
        from = unclosed(here + 1, 1);
    for (; count > 1 && from >= 0; --count)
        from = unclosed(from + by, by);
    if (from < 0)
        return false;
    int depth = 0;
    int to = from;
    for (;; ++to) {
        if (to > last)
            return false;
        const QChar c = at(to);
        depth += c == open ? 1 : c == close ? -1 : 0;
        if (depth == 0)
            break;
    }
    if (around) {
        *target = {from, to + 1, Target::Before};
        return true;
    }
    // Inside of a pair on lines of their own is the lines between.
    ++from;
    if (at(from) == '\n' && from < to)
        ++from;
    if (firstText(to) == to && startOf(to) > from)
        to = startOf(to);
    *target = {from, to, Target::Before};
    return true;
}

// Changes.

QString Vim::between(int from, int to) const {
    QTextCursor cursor(text());
    cursor.setPosition(from);
    cursor.setPosition(to, QTextCursor::KeepAnchor);
    return cursor.selectedText().replace(QChar::ParagraphSeparator, '\n');
}

// What's yanked goes on the clipboard too. What's deleted doesn't: it would
// take the place of what's about to be pasted over it.
void Vim::keep(const Command &command, const QString &text, bool lines, bool yanked) {
    if (command.store == '_')
        return;
    m_store = {text, lines};
    if (yanked || command.store == '+' || command.store == '*')
        emit copied(lines ? text + '\n' : text);
}

// A step of its own, which Qt would make one with what's typed right after it.
// Returns where what's written ends.
int Vim::write(int from, int to, const QString &now) {
    QTextCursor cursor(text());
    cursor.beginEditBlock();
    cursor.setPosition(from);
    cursor.setPosition(to, QTextCursor::KeepAnchor);
    cursor.insertText(now);
    cursor.endEditBlock();
    return cursor.position();
}

void Vim::change(int from, int to, const std::function<QString(const QString &)> &with) {
    const QString was = between(from, to), now = with(was);
    if (now != was)
        write(from, to, now);
}

// As often as was asked for, within what Plain could still open.
int Vim::within(int times, qsizetype size) {
    const qint64 most = 4 * Document::LargeFileBytes / qMax(qsizetype(1), size);
    return int(qBound(qint64(1), qint64(times), qMax(qint64(1), most)));
}

// Returns the line that's there then.
int Vim::removeLines(int first, int last) {
    int from = text()->findBlockByNumber(first).position(), to = endOf(text()->findBlockByNumber(last).position());
    // With the end of the last one, or else of the one before them. All of them
    // leave an empty one, for the file to still end in a newline.
    if (first > 0 || last < lastLine().blockNumber())
        last < text()->blockCount() - 1 ? ++to : --from;
    change(from, to, [](const QString &) { return QString(); });
    return qMin(first, lastLine().blockNumber());
}

// Told to, or for want of anything kept here, it's what was copied elsewhere.
bool Vim::ask(const Asked &put) {
    if (put.command.store != '+' && put.command.store != '*' && (!m_store.text.isEmpty() || m_store.lines))
        return false;
    m_asked = put;
    m_asked->revision = text()->revision();
    emit pasteRequested();
    return true;
}

void Vim::put(const Command &command, Store what) {
    const bool after = command.name == "p";
    const int times = within(command.count, what.text.size());
    if (what.lines) {
        QString lines;
        for (int i = 0; i < times; ++i)
            lines += (i > 0 ? "\n" : "") + what.text;
        const int start = after ? endOf(m_cursor) : startOf(m_cursor);
        write(start, start, after ? "\n" + lines : lines + "\n");
        go(firstText(after ? start + 1 : start));
        return;
    }
    const int start = after && at(m_cursor) != '\n' ? next(m_cursor) : m_cursor;
    const int stop = write(start, start, what.text.repeated(times));
    // On its last character, but for more than a line at its first.
    go(what.text.contains('\n') ? start : qMax(start, previous(stop)));
}

// Over a selection, which is what p puts next time.
void Vim::putOver(const Command &command, Store what, int from, int to, bool lines) {
    QString text;
    for (int i = 0; i < within(command.count, what.text.size()); ++i)
        text += (i > 0 && what.lines ? "\n" : "") + what.text;
    if (what.lines && !lines)
        text = '\n' + text + '\n';
    if (command.name == "p")
        keep({}, between(from, to), lines, false);
    const int stop = write(from, to, text), start = from + (what.lines && !lines ? 1 : 0);
    go(what.lines || lines ? firstText(start) : text.contains('\n') ? start : qMax(start, previous(stop)));
}

void Vim::paste(QString text) {
    const std::optional<Asked> asked = std::exchange(m_asked, std::nullopt);
    if (!asked || text.isEmpty() || !m_on || m_mode != Mode::Normal || !m_typed.isEmpty() || m_cursor != settled(asked->from)
        || asked->revision != this->text()->revision() || !m_document->editable())
        return;
    // What ends like a line is one, as Vim takes it.
    text.replace("\r\n", "\n").replace('\r', '\n');
    const bool lines = text.endsWith('\n'), was = std::exchange(m_busy, true);
    const Store what{lines ? text.chopped(1) : text, lines};
    const int steps = this->text()->availableUndoSteps();
    asked->over ? putOver(asked->command, what, asked->from, asked->to, asked->lines) : put(asked->command, what);
    if (!was)
        group(steps, asked->from);
    m_busy = was;
}

void Vim::join(int from, int lines) {
    QTextCursor cursor(text());
    cursor.beginEditBlock();
    int at = m_cursor;
    for (int i = 1; i < lines; ++i) {
        const int stop = endOf(from);
        if (stop >= end())
            break;
        const int words = firstText(stop + 1);
        const QChar first = this->at(words);
        // A space between them, unless there's one or nothing to part.
        const bool spaced = first != '\n' && first != ')' && stop > startOf(from) && !this->at(stop - 1).isSpace();
        cursor.setPosition(stop);
        cursor.setPosition(words, QTextCursor::KeepAnchor);
        cursor.insertText(spaced ? " " : "");
        at = stop;
    }
    cursor.endEditBlock();
    go(settled(at));
}

// What one command did, or was typed in one go, comes undone in one go. Qt
// counts smaller steps than it undoes at a time.
void Vim::undo(int times, bool redo) {
    const auto can = [&] { return redo ? text()->isRedoAvailable() : text()->isUndoAvailable(); };
    if (!can())
        return;
    QTextCursor cursor(text());
    int back = -1;
    for (; times > 0 && can(); --times) {
        const int steps = text()->availableUndoSteps();
        int to = steps + (redo ? 1 : -1);
        for (const Group &group : m_groups)
            if (steps == (redo ? group.from : group.to)) {
                to = redo ? group.to : group.from;
                back = group.cursor;
            }
        while (can() && (redo ? text()->availableUndoSteps() < to : text()->availableUndoSteps() > to))
            redo ? text()->redo(&cursor) : text()->undo(&cursor);
    }
    go(qMin(back < 0 ? cursor.position() : back, end()));
}

// The view goes along, so the cursor stays where it was on screen.
void Vim::halfPage(int direction, double share) {
    const int typed = m_typed.toInt(), shown = m_lastShown - m_firstShown + 1;
    const int lines = share < 1 && typed > 0 ? typed : qMax(1, int(shown * share) - (share < 1 ? 0 : 2));
    m_typed.clear();
    const int line = text()->findBlock(m_cursor).blockNumber(), to = qBound(0, line + direction * lines, lastLine().blockNumber());
    if (to == line)
        return;
    emit scrollRequested(to - line);
    const int column = m_column;
    m_cursor = positionAt(text()->findBlockByNumber(to), column, m_mode != Mode::Normal);
    m_column = column;
}

// Typing.

void Vim::insert(int position, int count) {
    separate();
    m_mode = Mode::Insert;
    m_session = {m_session.steps, m_session.cursor, position, position, count};
    go(position);
    disconnect(m_watching);
    m_watching = connect(text(), &QTextDocument::contentsChange, this, &Vim::typedInto);
}

// What a period types again: what's been typed in one place.
void Vim::typedInto(int from, int removed, int added) {
    if (from >= m_session.from && from + removed <= m_session.to) {
        m_session.to += added - removed;
    } else if (added == 0 && from + removed >= m_session.from && from + removed <= m_session.to) {
        // Backspace, past where it began.
        m_session.from = from;
        m_session.to -= removed;
    } else {
        // Somewhere else, or all of the text at once, as a reload does. That's
        // a new start, which a count isn't for.
        m_session.from = removed == 0 ? from : from + added;
        m_session.to = from + added;
        m_session.count = 1;
        m_session.opened = m_session.indented = false;
    }
}

void Vim::leaveInsert() {
    disconnect(m_watching);
    m_mode = Mode::Normal;
    const QString typed = between(m_session.from, m_session.to);
    if (!m_repeating)
        m_last.text = typed;
    int position = m_cursor;
    const int line = startOf(m_session.from), stop = m_session.from;
    if (typed.isEmpty() && m_session.indented && stop == endOf(line)) {
        // Nothing to indent, wherever the cursor has gone meanwhile.
        write(line, stop, {});
        position = position >= stop ? position - (stop - line) : qMin(position, line);
        m_session.from = m_session.to = line;
    }
    if (m_session.count > 1 && (m_session.opened || !typed.isEmpty())) {
        const QString once = (m_session.opened ? "\n" + between(startOf(m_session.from), m_session.from) : QString()) + typed;
        position = write(m_session.to, m_session.to, once.repeated(within(m_session.count - 1, once.size())));
    }
    separate();
    group(m_session.steps, m_session.cursor);
    go(position > startOf(position) ? previous(position) : position);
}

// Qt makes what's typed next a part of what was typed or put right before it,
// and undoes them together. It goes by where its own store of text ends, so a
// character that's put in and taken out again keeps them apart.
void Vim::separate() {
    // A repeated insert is one step already, after a save Qt starts a new one
    // by itself, and what can still be redone has to stay.
    if (m_repeating || !text()->isModified() || text()->isRedoAvailable())
        return;
    const bool was = std::exchange(m_busy, true);
    const int last = text()->characterCount() - 1;
    write(last, last, " ");
    text()->undo();
    text()->clearUndoRedoStacks(QTextDocument::RedoStack);
    m_busy = was;
}

void Vim::group(int steps, int cursor) {
    const int now = text()->availableUndoSteps();
    if (now <= steps)
        return;
    // Those after it can't be redone anymore.
    m_groups.removeIf([steps](const Group &group) { return group.to > steps; });
    m_groups.append({steps, now, cursor});
}

void Vim::select(Mode mode, int anchor, int cursor) {
    m_mode = mode;
    m_anchor = whole(anchor);
    cursor = whole(cursor);
    if (m_cursor != cursor)
        m_column = columnOf(cursor);
    m_cursor = cursor;
}

void Vim::go(int position, int column) {
    m_cursor = m_mode == Mode::Normal ? settled(whole(position)) : position;
    m_column = column >= 0 ? column : columnOf(m_cursor);
    if (m_mode == Mode::Normal)
        show();
}

void Vim::show() {
    m_shownAnchor = m_shownPosition = m_cursor;
    if (m_mode == Mode::Visual || m_mode == Mode::Lines) {
        const bool forward = m_cursor >= m_anchor;
        const int last = text()->characterCount() - 1;
        if (m_mode == Mode::Lines) {
            m_shownAnchor = forward ? startOf(m_anchor) : qMin(last, endOf(m_anchor) + 1);
            m_shownPosition = forward ? qMin(last, endOf(m_cursor) + 1) : startOf(m_cursor);
        } else {
            m_shownAnchor = forward ? m_anchor : qMin(last, next(m_anchor));
            m_shownPosition = forward ? qMin(last, next(m_cursor)) : m_cursor;
        }
    }
    emit changed();
}

void Vim::search(const QString &text, bool caseSensitive, bool go) {
    if (!m_on || !this->text())
        return;
    if (go)
        m_searchBackward = m_seeksBackward;
    else if (text != m_search)
        m_searchBackward = false;
    if (text != m_search || go)
        m_searchWord = false;
    // Nothing asks for what was looked for before.
    if (!go || !text.isEmpty())
        m_search = text;
    m_searchCase = caseSensitive;
    if (!go || m_search.isEmpty())
        return;
    const int found = match(m_searchBackward ? m_searchFrom : m_searchFrom + 1, m_searchBackward);
    if (found >= 0) {
        m_cursor = whole(found);
        m_column = columnOf(m_cursor);
    }
    show();
}

// :w, :q, :wq and :x, with an a for all of the one file there is, or a line.
static const QRegularExpression &commands() {
    static const QRegularExpression known(R"(^(?:(w|q|wq|x)a?(!?)|(\d+|\$))$)");
    return known;
}

QString Vim::problemWith(const QString &line) const {
    const QString typed = line.trimmed();
    return typed.isEmpty() || commands().match(typed).hasMatch() ? QString() : tr("Plain has no :%1").arg(typed);
}

void Vim::command(const QString &line) {
    const auto match = commands().match(line.trimmed());
    const QString what = match.captured(1), number = match.captured(3);
    if (what == "w") {
        emit saveRequested();
    } else if (what == "q" && match.captured(2).isEmpty()) {
        emit closeRequested();
    } else if (what == "q") {
        emit discardRequested();
    } else if (!what.isEmpty()) {
        emit saveAndCloseRequested(what == "wq");
    } else if (!number.isEmpty()) {
        const int last = lastLine().blockNumber(), there = number == "$" ? last : qBound(0, number.toInt() - 1, last);
        m_mode = Mode::Normal;
        go(firstText(text()->findBlockByNumber(there).position()));
    }
}
