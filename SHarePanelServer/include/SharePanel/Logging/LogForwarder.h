#pragma once

#include "SharePanel/Logging/UnifiedLog.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrl>

#include <cstdlib>
#include <deque>
#include <mutex>

namespace sc::logging {

// 把本进程产生的 unified-log-v1 日志批量上报到日志服务器。
// 通过环境变量 SHAREPANEL_LOG_SERVER_URL 指定，默认 http://127.0.0.1:19630/api/ingest。
// 设为 "0" / "off" / "none" 可关闭；上报失败时保留待发队列并重试。
class LogForwarder {
public:
    static LogForwarder& instance() {
        static LogForwarder forwarder;
        return forwarder;
    }

    static void configure(const QString& url = QString()) {
        instance().configureImpl(url);
    }

    static void enqueue(const QJsonObject& entry) {
        if (entry.isEmpty()) return;
        instance().enqueueImpl(entry);
    }

    static void enqueue(const QJsonArray& entries) {
        if (entries.isEmpty()) return;
        instance().enqueueBatchImpl(entries);
    }

private:
    LogForwarder() = default;
    ~LogForwarder() = default;

    void configureImpl(const QString& url) {
        std::lock_guard<std::mutex> lock(mutex_);
        QString resolved = url.trimmed();
        if (resolved.isEmpty()) {
            const QByteArray env = qgetenv("SHAREPANEL_LOG_SERVER_URL");
            resolved = QString::fromUtf8(env).trimmed();
        }
        if (resolved.isEmpty()) {
            resolved = QStringLiteral("http://127.0.0.1:19630/api/ingest");
        }
        const QString lower = resolved.toLower();
        enabled_ = !(lower == QLatin1String("0") || lower == QLatin1String("off") ||
                     lower == QLatin1String("none") || lower == QLatin1String("false"));
        endpoint_ = resolved;
    }

    void ensureInitialized() {
        std::call_once(initFlag_, [this]() {
            configureImpl(QString());
            if (!qobject_cast<QCoreApplication*>(QCoreApplication::instance())) {
                // 仅在存在 Qt 事件循环时启动定时上报
                return;
            }
            QMetaObject::invokeMethod(qApp, [this]() {
                nam_ = new QNetworkAccessManager(qApp);
                timer_ = new QTimer(qApp);
                timer_->setInterval(500);
                QObject::connect(timer_, &QTimer::timeout, qApp, [this]() { flush(); });
                timer_->start();
            }, Qt::QueuedConnection);
        });
    }

    void enqueueImpl(const QJsonObject& entry) {
        ensureInitialized();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!enabled_) return;
            pending_.push_back(entry);
            trimPending();
        }
        scheduleFlush();
    }

    void enqueueBatchImpl(const QJsonArray& entries) {
        ensureInitialized();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!enabled_) return;
            for (const QJsonValue& value : entries) {
                if (value.isObject()) pending_.push_back(value.toObject());
            }
            trimPending();
        }
        scheduleFlush();
    }

    void trimPending() {
        while (pending_.size() > kMaxPending) {
            pending_.pop_front();
        }
    }

    void scheduleFlush() {
        if (qApp) {
            QMetaObject::invokeMethod(qApp, [this]() { flush(); }, Qt::QueuedConnection);
        }
    }

    void flush() {
        if (!nam_ || inFlight_) return;
        QJsonArray batch;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!enabled_ || pending_.empty()) return;
            const std::size_t count = std::min<std::size_t>(pending_.size(), 200);
            for (std::size_t i = 0; i < count; ++i) {
                batch.append(pending_.front());
                pending_.pop_front();
            }
        }
        const QUrl url(endpoint_);
        QNetworkRequest request(url);
        request.setHeader(QNetworkRequest::ContentTypeHeader,
                          QStringLiteral("application/json"));
        inFlight_ = true;
        QNetworkReply* reply = nam_->post(
            request, QJsonDocument(QJsonObject{{QStringLiteral("entries"), batch}})
                         .toJson(QJsonDocument::Compact));
        QTimer::singleShot(4000, reply, &QNetworkReply::abort);
        QObject::connect(reply, &QNetworkReply::finished, qApp, [this, reply, batch]() {
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const bool ok = reply->error() == QNetworkReply::NoError && status >= 200 && status < 300;
            reply->deleteLater();
            inFlight_ = false;
            if (!ok) {
                std::lock_guard<std::mutex> lock(mutex_);
                for (int i = batch.size() - 1; i >= 0; --i) {
                    pending_.push_front(batch.at(i).toObject());
                }
                trimPending();
            }
        });
    }

    static constexpr std::size_t kMaxPending = 5000;
    std::once_flag initFlag_;
    std::mutex mutex_;
    QString endpoint_ = QStringLiteral("http://127.0.0.1:19630/api/ingest");
    bool enabled_ = true;
    std::deque<QJsonObject> pending_;
    QNetworkAccessManager* nam_ = nullptr;
    QTimer* timer_ = nullptr;
    bool inFlight_ = false;
};

} // namespace sc::logging
