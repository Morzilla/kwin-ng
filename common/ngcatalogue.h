/*
 * SPDX-FileCopyrightText: 2026 Morzilla
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

// The catalogues of the NG texts. English and Italian are written in the code; this finds the other languages: gettext's
// .mo files in the languages' folders (Breeze NG, Dolphin NG), or the .po files themselves, put in the program as Qt
// resources (Dialog NG, ng-recent, KWin NG: nothing to install beside them). The same file in all of them.
//
// The file is read here and not through gettext: gettext goes by the LANGUAGE variable of the process, which KDE's i18n
// changes for a moment at each of its own lookups, under a lock of its own (a thread asking meanwhile got another
// language); it passes over English when a language after it has a catalogue; and it finds nothing where the system has
// not the language's locale. Read once, then only looked at: safe from any thread.

#pragma once

#ifndef NG_CATALOGUE_NO_KI18N // (a program without KDE's i18n: the languages are then read from the environment)
#include <KLocalizedString>
#endif

#include <QByteArray>
#include <QFile>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>
#include <QtEndian>

#include <algorithm>
#include <cstring>

class NgCatalogue
{
public:
    // folder: where the languages' folders are (share/locale), or a folder of resources (":/...") with <language>.po files.
    // NG_LOCALEDIR stands in for it: a catalogue tried before it is installed
    NgCatalogue(const char *name, const char *folder)
    {
        const QString asked = qEnvironmentVariable("NG_LOCALEDIR");
        const QString base = asked.isEmpty() ? QString::fromUtf8(folder) : asked;
        const QStringList languages = sessionLanguages();
        for (const QString &language : languages) {
            if (language.startsWith(QLatin1String("en")) || language == QLatin1String("C")) {
                return; // (the texts of the code)
            }
            // (the language alone: "it" of "it_IT", "it-IT", "it@euro")
            qsizetype tag = 0;
            while (tag < language.size() && language.at(tag).isLetter()) {
                ++tag;
            }
            if (language.left(tag).compare(QLatin1String("it"), Qt::CaseInsensitive) == 0) {
                m_italian = true;
                return;
            }
            // "pt_BR", then "pt"; "sr@latin", then "sr"
            for (QString tried = language; !tried.isEmpty();) {
                if (load(base.startsWith(QLatin1Char(':')) ? QStringLiteral("%1/%2.po").arg(base, tried)
                                                           : QStringLiteral("%1/%2/LC_MESSAGES/%3.mo").arg(base, tried, QString::fromUtf8(name)))) {
                    return;
                }
                const qsizetype cut = qMax(qMax(tried.lastIndexOf(QLatin1Char('_')), tried.lastIndexOf(QLatin1Char('-'))), tried.lastIndexOf(QLatin1Char('@')));
                tried.truncate(qMax<qsizetype>(0, cut));
            }
        }
    }

    QString text(const char *english, const char *italian) const
    {
        if (m_italian) {
            return QString::fromUtf8(italian);
        }
        const QByteArray found = m_texts.isEmpty() ? QByteArray() : form(m_texts.value(QByteArray::fromRawData(english, int(std::strlen(english)))), 0);
        return found.isEmpty() ? QString::fromUtf8(english) : QString::fromUtf8(found);
    }

    QString text(const char *context, const char *english, const char *italian) const
    {
        if (m_italian) {
            return QString::fromUtf8(italian);
        }
        const QByteArray found = m_texts.isEmpty() ? QByteArray() : form(m_texts.value(QByteArray(context) + '\004' + english), 0);
        return found.isEmpty() ? QString::fromUtf8(english) : QString::fromUtf8(found);
    }

    QString text(qint64 count, const char *one, const char *many, const char *oneItalian, const char *manyItalian) const
    {
        if (m_italian) {
            return QString::fromUtf8(count == 1 ? oneItalian : manyItalian);
        }
        const QByteArray found = m_texts.isEmpty() ? QByteArray() : form(m_texts.value(QByteArray::fromRawData(one, int(std::strlen(one)))), plural(qAbs(count)));
        return found.isEmpty() ? QString::fromUtf8(count == 1 ? one : many) : QString::fromUtf8(found);
    }

    // which form a number takes: the rule of the catalogue's header ("plural=n%10==1 && n%100!=11 ? 0 : ...", C's operators)
    int plural(qint64 count) const
    {
        const char *at = m_rule.constData();
        const qint64 result = m_rule.isEmpty() ? (count == 1 ? 0 : 1) : choice(at, count);
        return result < 0 || result > 99 ? 99 : int(result); // (a form that is not there: the English text, see form())
    }

private:
    static QStringList sessionLanguages()
    {
#ifndef NG_CATALOGUE_NO_KI18N
        return KLocalizedString::languages();
#else
        // (as gettext does: the locale, and before it the list of LANGUAGE, unless the locale is the plain one)
        QString locale;
        for (const char *name : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
            if (locale = qEnvironmentVariable(name); !locale.isEmpty()) {
                break;
            }
        }
        auto plain = [](const QString &one) { // (without the codeset: "sr_RS.UTF-8@latin" is "sr_RS@latin")
            const qsizetype dot = one.indexOf(QLatin1Char('.')), at = one.indexOf(QLatin1Char('@'), dot);
            return dot < 0 ? one : one.left(dot) + (at < 0 ? QString() : one.mid(at));
        };
        if (locale.isEmpty() || plain(locale) == QLatin1String("C") || plain(locale) == QLatin1String("POSIX")) {
            return {};
        }
        QStringList languages;
        const QStringList asked = qEnvironmentVariable("LANGUAGE").split(QLatin1Char(':'), Qt::SkipEmptyParts) + QStringList{locale};
        for (const QString &one : asked) {
            languages << plain(one);
        }
        return languages;
#endif
    }

    static QByteArray form(const QByteArray &texts, int index)
    {
        int from = 0;
        for (int i = 0; i < index; ++i) {
            const int end = texts.indexOf('\0', from);
            if (end < 0) {
                return QByteArray();
            }
            from = end + 1;
        }
        const int end = texts.indexOf('\0', from);
        return texts.mid(from, end < 0 ? -1 : end - from);
    }

    bool load(const QString &path)
    {
        m_rule.clear();
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            return false;
        }
        const QByteArray data = file.readAll();
        if (path.endsWith(QLatin1String(".po"))) {
            return readPo(data);
        }
        if (data.size() < 28) {
            return false;
        }
        const quint32 magic = qFromLittleEndian<quint32>(data.constData());
        if (magic != 0x950412deu && magic != 0xde120495u) {
            return false;
        }
        const bool little = magic == 0x950412deu;
        auto number = [&data, little](quint64 at) -> quint32 {
            if (at + 4 > quint64(data.size())) {
                return 0;
            }
            return little ? qFromLittleEndian<quint32>(data.constData() + at) : qFromBigEndian<quint32>(data.constData() + at);
        };
        auto piece = [&data, &number](quint64 entry) -> QByteArray {
            const quint64 length = number(entry), at = number(entry + 4);
            return at + length <= quint64(data.size()) ? data.mid(int(at), int(length)) : QByteArray();
        };
        const quint32 count = number(8);
        const quint64 originals = number(12), translations = number(16);
        if (originals + quint64(count) * 8 > quint64(data.size()) || translations + quint64(count) * 8 > quint64(data.size())) {
            return false;
        }
        for (quint32 i = 0; i < count; ++i) {
            const QByteArray original = piece(originals + quint64(i) * 8), translation = piece(translations + quint64(i) * 8);
            keep(original, translation);
        }
        return !m_texts.isEmpty();
    }

    static QList<QByteArray> tags(const QByteArray &text)
    {
        QList<QByteArray> found;
        for (qsizetype from = text.indexOf('<'); from >= 0; from = text.indexOf('<', from + 1)) {
            const qsizetype to = text.indexOf('>', from);
            if (to < 0) {
                break;
            }
            found << text.mid(from, to - from + 1);
            from = to;
        }
        std::sort(found.begin(), found.end());
        return found;
    }

    void keep(const QByteArray &original, const QByteArray &translation)
    {
        if (original.isEmpty()) { // the header
            const int rule = translation.indexOf("plural=", translation.indexOf("Plural-Forms:"));
            if (translation.contains("Plural-Forms:") && rule >= 0) {
                m_rule = translation.mid(rule + 7);
                const int end = m_rule.indexOf(';');
                m_rule.truncate(end < 0 ? qMax(0, int(m_rule.indexOf('\n'))) : end);
                if (m_rule.size() > 1000) { // (the longest in use has some 200: not one to exhaust the stack with)
                    m_rule.clear();
                }
            }
            return;
        }
        // (the tags of a formatted text, its links among them, are the program's: a translation that has others is not used)
        if (tags(original) != tags(translation)) {
            return;
        }
        // (a text with a plural is kept under its singular)
        const int end = original.indexOf('\0');
        m_texts.insert(end < 0 ? original : original.left(end), translation);
    }

    // a .po file as it is written: each text as msgfmt would give it, without the ones marked as guesses (fuzzy)
    bool readPo(const QByteArray &data)
    {
        QByteArray context, original, translation;
        QByteArray *field = nullptr;
        bool hasContext = false, fuzzy = false, any = false;
        auto finish = [&] {
            // (the header counts also when marked: msgfmt takes it all the same)
            if (any && (!fuzzy || (original.isEmpty() && !hasContext)) && !translation.isEmpty() && !translation.startsWith('\0')) {
                keep(hasContext ? context + '\004' + original : original, translation);
            }
            context.clear();
            original.clear();
            translation.clear();
            field = nullptr;
            hasContext = fuzzy = any = false;
        };
        QByteArray ignored; // (the plural's English: the singular finds the text)
        const QList<QByteArray> lines = data.split('\n');
        for (const QByteArray &raw : lines) {
            const QByteArray line = raw.trimmed();
            if (line.isEmpty()) {
                finish();
                continue;
            }
            // (a new text also without an empty line before it: its comments, its context or its English come after a translation)
            if (field == &translation && (line.startsWith('#') || line.startsWith("msgctxt") || line.startsWith("msgid"))) {
                finish();
            }
            if (line.startsWith('#')) {
                fuzzy = fuzzy || (line.startsWith("#,") && line.contains("fuzzy"));
                continue;
            }
            const int open = line.indexOf('"'), close = line.lastIndexOf('"');
            if (open < 0 || close <= open) {
                continue;
            }
            if (line.startsWith("msgctxt")) {
                field = &context;
                hasContext = true;
            } else if (line.startsWith("msgid_plural")) {
                ignored.clear();
                field = &ignored;
            } else if (line.startsWith("msgid")) {
                field = &original;
                any = true;
            } else if (line.startsWith("msgstr")) {
                if (field == &translation) {
                    translation += '\0'; // (the next form)
                }
                field = &translation;
            }
            if (field) {
                for (int i = open + 1; i < close; ++i) {
                    char c = line.at(i);
                    if (c == '\\' && i + 1 < close) {
                        c = line.at(++i);
                        c = c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c;
                    }
                    *field += c;
                }
            }
        }
        finish();
        return !m_texts.isEmpty();
    }

    // the rule's expression, read as it is worked out: from what binds least to what binds most
    static void blanks(const char *&at)
    {
        while (*at == ' ' || *at == '\t') {
            ++at;
        }
    }
    static bool take(const char *&at, const char *sign)
    {
        blanks(at);
        const std::size_t length = std::strlen(sign);
        if (std::strncmp(at, sign, length) != 0) {
            return false;
        }
        at += length;
        return true;
    }
    static qint64 choice(const char *&at, qint64 n)
    {
        const qint64 condition = either(at, n);
        if (!take(at, "?")) {
            return condition;
        }
        const qint64 yes = choice(at, n);
        take(at, ":");
        const qint64 no = choice(at, n);
        return condition ? yes : no;
    }
    static qint64 either(const char *&at, qint64 n)
    {
        qint64 value = both(at, n);
        while (take(at, "||")) {
            const qint64 other = both(at, n);
            value = value || other;
        }
        return value;
    }
    static qint64 both(const char *&at, qint64 n)
    {
        qint64 value = equal(at, n);
        while (take(at, "&&")) {
            const qint64 other = equal(at, n);
            value = value && other;
        }
        return value;
    }
    static qint64 equal(const char *&at, qint64 n)
    {
        qint64 value = compared(at, n);
        for (;;) {
            if (take(at, "==")) {
                value = value == compared(at, n);
            } else if (take(at, "!=")) {
                value = value != compared(at, n);
            } else {
                return value;
            }
        }
    }
    static qint64 compared(const char *&at, qint64 n)
    {
        qint64 value = sum(at, n);
        for (;;) {
            if (take(at, "<=")) {
                value = value <= sum(at, n);
            } else if (take(at, ">=")) {
                value = value >= sum(at, n);
            } else if (take(at, "<")) {
                value = value < sum(at, n);
            } else if (take(at, ">")) {
                value = value > sum(at, n);
            } else {
                return value;
            }
        }
    }
    static qint64 sum(const char *&at, qint64 n)
    {
        qint64 value = product(at, n);
        for (;;) {
            if (take(at, "+")) {
                value += product(at, n);
            } else if (take(at, "-")) {
                value -= product(at, n);
            } else {
                return value;
            }
        }
    }
    static qint64 product(const char *&at, qint64 n)
    {
        qint64 value = single(at, n);
        for (;;) {
            if (take(at, "%")) {
                const qint64 by = single(at, n);
                value = by ? value % by : 0;
            } else if (take(at, "*")) {
                value *= single(at, n);
            } else if (take(at, "/")) {
                const qint64 by = single(at, n);
                value = by ? value / by : 0;
            } else {
                return value;
            }
        }
    }
    static qint64 single(const char *&at, qint64 n)
    {
        blanks(at);
        if (*at == '!' && at[1] != '=') {
            ++at;
            return !single(at, n);
        }
        if (*at == '(') {
            ++at;
            const qint64 value = choice(at, n);
            take(at, ")");
            return value;
        }
        if (*at == 'n') {
            ++at;
            return n;
        }
        qint64 value = 0;
        while (*at >= '0' && *at <= '9') {
            value = value * 10 + (*at++ - '0');
        }
        return value;
    }

    bool m_italian = false;
    QHash<QByteArray, QByteArray> m_texts;
    QByteArray m_rule;
};
