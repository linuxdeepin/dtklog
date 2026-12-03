// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: LGPL-2.1-or-later
#ifndef DTKLOG_LOGSTREAM_P_H
#define DTKLOG_LOGSTREAM_P_H

#include "dlog_global.h"
#include <QDebug>
#include <QObject>
#include <private/qtextstream_p.h>
#include <utility>
#include <memory>

DLOG_CORE_BEGIN_NAMESPACE
namespace detail {

// Logger::write() must keep returning QDebug for existing binaries. Qt's public
// QDebug API has no finalization callback. Use the already-required CorePrivate
// dependency to observe destruction of its QTextStream, independent of message
// handlers and Qt category filters. Explicit member-pointer instantiation keeps
// this bridge checked against the Qt headers, without assuming byte offsets or
// replacing any Qt class. Keep all Qt-private access in this one header.
Q_DECL_HIDDEN QTextStream &debugTextStream(QDebug &debug);
Q_DECL_HIDDEN QTextStreamPrivate &textStreamPrivate(QTextStream &stream);

template <typename Member, Member QDebug::*member>
struct DebugStreamAccess
{
    friend QTextStream &debugTextStream(QDebug &debug)
    { return (debug.*member)->ts; }
};
template struct DebugStreamAccess<decltype(QDebug::stream), &QDebug::stream>;

template <typename Member, Member QTextStream::*member>
struct TextStreamAccess
{
    friend QTextStreamPrivate &textStreamPrivate(QTextStream &stream)
    { return *(stream.*member); }
};
template struct TextStreamAccess<decltype(QTextStream::d_ptr), &QTextStream::d_ptr>;

template <typename Complete>
struct StreamCompletion
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    : QObject
#endif
{
    QString buffer;
    Complete complete;
    explicit StreamCompletion(Complete callback) : complete(std::move(callback)) {}
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    ~StreamCompletion() override
    { complete(buffer); }
#endif
};

template <typename Complete>
inline QDebug completedStream(Complete complete)
{
    // One allocation owns both text and callback until the final QDebug copy.
    // Avoid std::function's extra allocation and repeated metadata copies.
    const auto record = std::make_shared<StreamCompletion<Complete>>(std::move(complete));
    QDebug debug(&record->buffer);
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    // QTextStream disconnects and clears this connection on destruction.
    // Its slot keeps record alive; releasing the slot submits the QString.
    textStreamPrivate(debugTextStream(debug)).aboutToCloseConnection =
        QObject::connect(record.get(), &QObject::destroyed, [record]() {});
#else
    QObject::connect(&textStreamPrivate(debugTextStream(debug)).deviceClosedNotifier,
                     &QObject::destroyed, [record]() {
        record->complete(record->buffer);
    });
#endif
    return debug;
}

} // namespace detail
DLOG_CORE_END_NAMESPACE
#endif
