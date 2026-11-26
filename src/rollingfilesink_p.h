// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <spdlog/spdlog.h>
#include <spdlog/details/file_helper.h>
#include <spdlog/details/null_mutex.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/details/os.h>

#include "rollingfile_p.h"
#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

#ifndef SPDLOG_VERSION_CHECK
#define SPDLOG_VERSION_CHECK(major, minor, patch) (major * 10000 + minor * 100 + patch)
#endif

DLOG_CORE_BEGIN_NAMESPACE

using namespace spdlog;

enum RollingInterval {
    RI_Minutely = 0, RI_Hourly, RI_HalfDaily, RI_Daily, RI_Weekly, RI_Monthly
};

inline QString rollingDatePattern(RollingInterval interval)
{
    switch (interval) {
    case RI_Minutely: return QStringLiteral(".yyyy-MM-dd-hh-mm");
    case RI_Hourly: return QStringLiteral(".yyyy-MM-dd-hh");
    case RI_HalfDaily: return QStringLiteral(".yyyy-MM-dd-ap");
    case RI_Daily: return QStringLiteral(".yyyy-MM-dd");
    case RI_Weekly: return QStringLiteral(".yyyy-ww");
    case RI_Monthly: return QStringLiteral(".yyyy-MM");
    }
    return QStringLiteral(".yyyy-MM-dd");
}

// DTK has already formatted the message. Preserve explicit newlines, adding
// just one record terminator when the caller's format has none.
class LogRecordFormatter final : public formatter {
public:
    void format(const details::log_msg &msg, memory_buf_t &dest) override
    {
        if (msg.payload.size() > 0)
            dest.append(msg.payload.data(), msg.payload.data() + msg.payload.size());
        if (msg.payload.size() == 0 || msg.payload.data()[msg.payload.size() - 1] != '\n')
            dest.push_back('\n');
    }
    std::unique_ptr<formatter> clone() const override
    {
        return std::unique_ptr<formatter>(new LogRecordFormatter);
    }
};

// The sink owns all file I/O through spdlog::details::file_helper. Its mutex
// protects this sink, as in the original backend. Independent processes do not
// coordinate rotation of a shared path.
template <typename Mutex>
class rolling_file_sink final : public sinks::base_sink<Mutex> {
public:
    rolling_file_sink(filename_t filename, std::size_t maxSize, std::size_t maxFiles,
                      bool rollingOnOpen = false, RollingInterval interval = RI_Daily)
        : m_path(QString::fromStdString(filename)),
          m_maxSize(maxSize), m_maxFiles(maxFiles), m_interval(interval)
    {
        if (maxSize == 0 || maxFiles > 200000)
            throw spdlog_ex("invalid rolling log limits");
        // Open once and retain the descriptor and size, as in the original sink.
        if (!QDir().mkpath(QFileInfo(m_path).absolutePath()))
            throw spdlog_ex("cannot create log directory " + m_path.toStdString());
        openCurrentFile();
        if (rollingOnOpen && m_size > 0)
            rotate();
        this->set_formatter(std::unique_ptr<formatter>(new LogRecordFormatter));
    }

    filename_t filename()
    {
        std::lock_guard<Mutex> guard(this->mutex_);
        return m_path.toStdString();
    }
    std::size_t filesize()
    {
        std::lock_guard<Mutex> guard(this->mutex_);
        return m_open ? m_file.size() : std::size_t(QFileInfo(m_path).size());
    }
    void set_max_files(std::size_t limit)
    {
        if (limit > 200000)
            throw spdlog_ex("log file count cannot exceed 200000");
        std::lock_guard<Mutex> guard(this->mutex_);
        m_maxFiles = limit;
    }
    void set_max_size(std::size_t limit)
    {
        if (!limit)
            throw spdlog_ex("log size limit cannot be zero");
        std::lock_guard<Mutex> guard(this->mutex_);
        m_maxSize = limit;
    }
    void set_interval(RollingInterval interval)
    {
        std::lock_guard<Mutex> guard(this->mutex_);
        m_interval = interval;
        updateDeadline();
    }

protected:
    void sink_it_(const details::log_msg &msg) override
    {
        memory_buf_t formatted;
        this->formatter_->format(msg, formatted);
        try {
            if (!m_open)
                openCurrentFile();
            const qint64 now = std::chrono::duration_cast<std::chrono::milliseconds>(
                msg.time.time_since_epoch()).count();
            const bool expired = m_nextRotationMs > 0 && now >= m_nextRotationMs;
            const bool oversized = formatted.size() > m_maxSize
                || m_size > m_maxSize - formatted.size();
            if (m_size == 0 && expired) {
                m_periodStart = QDateTime::fromMSecsSinceEpoch(now);
                updateDeadline();
            }
            const bool rotated = m_size > 0 && (expired || oversized);
            if (rotated)
                rotate();
            m_file.write(formatted);
            // Preserve synchronous output: flush stdio after each record.
            m_file.flush();
            m_size += formatted.size();
            if (rotated && m_maxFiles > 0)
                removeOldFiles();
        } catch (...) {
            // A failed stdio stream must not poison every subsequent record.
            m_file.close();
            m_open = false;
            throw;
        }
    }
    void flush_() override
    {
        if (m_open)
            m_file.flush();
    }

private:
    QDateTime nextRotation(const QDateTime &start) const
    {
        return detail::nextRollover(static_cast<RollingFileAppender::DatePattern>(m_interval), start);
    }
    void updateDeadline()
    {
        const QDateTime next = nextRotation(m_periodStart);
        m_nextRotationMs = next.isValid() ? next.toMSecsSinceEpoch() : 0;
    }
    void resetPeriod(const QFileInfo &info)
    {
        m_periodStart = info.size() > 0 && info.lastModified().isValid()
            ? info.lastModified() : QDateTime::currentDateTime();
        updateDeadline();
    }
    void openCurrentFile()
    {
        m_file.open(m_path.toStdString(), false);
        m_open = true;
        const QFileInfo info(m_path);
        m_size = m_file.size();
        resetPeriod(info);
    }
    QString archiveSuffix() const
    {
        return QDateTime::currentDateTime().toString(QStringLiteral(".yyyy-MM-dd-hh-mm-ss"));
    }
    void rotate()
    {
        m_file.close();
        m_open = false;
        const QString prefix = m_path + archiveSuffix();
        if (prefix != m_archivePrefix) {
            m_archivePrefix = prefix;
            m_sequence = 0;
        }
        for (;;) {
            const QString candidate = prefix + (m_sequence ? QLatin1Char('.') + QString::number(m_sequence) : QString());
            if (m_sequence == (std::numeric_limits<quint64>::max)())
                throw spdlog_ex("log archive sequence exhausted");
            ++m_sequence;
            const QFileInfo destination(candidate);
            if (destination.exists() || destination.isSymLink())
                continue;
            QFile source(m_path);
            // QFile::rename refuses an existing destination. Never truncate
            // the active file or overwrite a previous archive on failure.
            if (source.rename(candidate))
                break;
            const QFileInfo after(candidate);
            if (after.exists() || after.isSymLink())
                continue;
            throw spdlog_ex("cannot archive log " + m_path.toStdString()
                            + ": " + source.errorString().toStdString());
        }
        openCurrentFile();
    }
    static bool isArchiveDate(const QString &suffix)
    {
        const QStringList patterns {
            QStringLiteral(".yyyy-MM-dd-hh-mm-ss"), QStringLiteral(".yyyy-MM-dd-hh-mm"),
            QStringLiteral(".yyyy-MM-dd-hh"), QStringLiteral(".yyyy-MM-dd-ap"),
            QStringLiteral(".yyyy-MM-dd"), QStringLiteral(".yyyy-MM")
        };
        for (const QString &pattern : patterns) {
            const QDateTime parsed = QDateTime::fromString(suffix, pattern);
            if (parsed.isValid() && parsed.toString(pattern) == suffix)
                return true;
        }
        // ISO week-year + week number; Qt's date format has no week token.
        if (suffix.size() == 8) {
            const int year = suffix.mid(1, 4).toInt();
            const int week = suffix.mid(6, 2).toInt();
            return QDate(year, 12, 28).isValid()
                && week >= 1 && week <= QDate(year, 12, 28).weekNumber();
        }
        return false;
    }
    void removeOldFiles()
    {
        const QFileInfo active(m_path);
        const QDir dir(active.absolutePath());
        // Recognize the six supported calendar patterns and historical
        // seconds-resolution archives. Arbitrary prefix matches are unsafe.
        const QRegularExpression archivePattern(
            QLatin1Char('^') + QRegularExpression::escape(active.fileName())
            + QStringLiteral("(\\.\\d{4}-\\d{2}(?:-\\d{2}(?:-\\d{2}(?:-\\d{2}(?:-\\d{2})?)?|-am|-pm)?)?)(?:\\.(\\d+))?$"));
        struct Archive {
            QString path;
            qint64 modified;
            QString stamp;
            quint64 sequence;
        };
        std::vector<Archive> archives;
        // Retention supplies its own ordering; do not sort the whole directory.
        // Enumerate names without requesting file types for unrelated entries.
        // QFileInfo is constructed only after the archive name matches.
        const auto entries = dir.entryList(QDir::AllEntries | QDir::System
            | QDir::Hidden | QDir::NoDotAndDotDot, QDir::NoSort);
        const QString archivePrefix = active.fileName() + QLatin1Char('.');
        for (const QString &name : entries) {
            if (!name.startsWith(archivePrefix))
                continue;
            const auto match = archivePattern.match(name);
            if (!match.hasMatch() || !isArchiveDate(match.captured(1)))
                continue;
            const QFileInfo entry(dir.filePath(name));
            if (!entry.isSymLink() && entry.isFile())
                archives.push_back({entry.absoluteFilePath(), entry.lastModified().toMSecsSinceEpoch(),
                                    match.captured(1), match.captured(2).toULongLong()});
        }
        // Parse and stat once per archive, not again on every comparison.
        std::sort(archives.begin(), archives.end(), [](const Archive &a, const Archive &b) {
            if (a.modified != b.modified)
                return a.modified > b.modified;
            if (a.stamp != b.stamp)
                return a.stamp > b.stamp;
            return a.sequence > b.sequence;
        });
        // Preserve the existing API: the limit includes the active log.
        for (int i = static_cast<int>(m_maxFiles - 1); i < static_cast<int>(archives.size()); ++i) {
            const QFileInfo entry(archives.at(i).path);
            if (!entry.isSymLink() && entry.isFile() && !QFile::remove(entry.absoluteFilePath()))
                throw spdlog_ex("cannot remove log archive " + entry.absoluteFilePath().toStdString());
        }
    }

    QString m_path;
    std::size_t m_maxSize;
    std::size_t m_maxFiles;
    std::size_t m_size = 0;
    RollingInterval m_interval;
    QDateTime m_periodStart;
    qint64 m_nextRotationMs = 0;
    QString m_archivePrefix;
    quint64 m_sequence = 0;
    bool m_open = false;
    details::file_helper m_file;
};

using rolling_file_sink_mt = rolling_file_sink<std::mutex>;
using rolling_file_sink_st = rolling_file_sink<details::null_mutex>;

DLOG_CORE_END_NAMESPACE
