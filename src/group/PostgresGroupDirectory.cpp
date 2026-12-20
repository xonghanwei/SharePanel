#include "PostgresGroupDirectory.h"

#include <QSqlError>
#include <QSqlQuery>
#include <QStringList>
#include <QThread>
#include <QVariant>

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <utility>

#include "PostgresSchema.h"

namespace sc {

namespace {

void setError(std::string* error, const std::string& message) {
    if (error) {
        *error = message;
    }
}

void setSqlError(std::string* error, const QSqlError& sqlError) {
    setError(error, sqlError.text().toStdString());
}

constexpr qint64 kGroupAllocationLockKey = 0x53484731LL;          // "SHG1"
constexpr qint64 kProgramTypeAllocationLockKey = 0x53485431LL;   // "SHT1"

std::atomic<std::uint64_t> gPgConnectionSequence{0};

QString nextPgConnectionName() {
    return QStringLiteral("sharepanel-group-postgres-%1")
        .arg(static_cast<qulonglong>(gPgConnectionSequence.fetch_add(1)));
}

} // namespace

class PostgresConnectionLease;

class PostgresConnectionPool;

class PostgresConnectionLease final : public QSqlConnectionLease {
public:
    PostgresConnectionLease(std::shared_ptr<PostgresConnectionPool> pool,
                            QThread* owner,
                            const QString& connectionName,
                            QSqlDatabase db);
    ~PostgresConnectionLease() override;

    QSqlDatabase& database() override;

private:
    friend class PostgresConnectionPool;

    std::shared_ptr<PostgresConnectionPool> pool_;
    QThread* owner_ = nullptr;
    QString connectionName_;
    QSqlDatabase db_;
    bool broken_ = false;
};

// Thread-aware RAII connection pool. Every borrowed connection is created on
// and returned from the calling thread; active leases are capped by poolSize.
class PostgresConnectionPool
    : public std::enable_shared_from_this<PostgresConnectionPool> {
public:
    explicit PostgresConnectionPool(const PostgresStoreOptions& options)
        : options_(options) {
        const std::size_t size = options.poolSize == 0 ? 1 : options.poolSize;
        maxActive_ = size;
        maxIdle_ = size;
    }

    ~PostgresConnectionPool() {
        std::map<QThread*, QString> idle;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            idle.swap(idle_);
        }
        for (const auto& entry : idle) {
            QSqlDatabase::removeDatabase(entry.second);
        }
    }

    std::shared_ptr<QSqlConnectionLease> acquire(std::string* error) {
        QThread* self = QThread::currentThread();
        QString reuseName;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() { return active_ < maxActive_; });
            ++active_;
            const auto it = idle_.find(self);
            if (it != idle_.end()) {
                reuseName = it->second;
                idle_.erase(it);
            }
        }

        if (!reuseName.isEmpty()) {
            QSqlDatabase reused = QSqlDatabase::database(reuseName, false);
            if (reused.isValid() && reused.isOpen()) {
                return std::make_shared<PostgresConnectionLease>(
                    shared_from_this(), self, reuseName, std::move(reused));
            }
            reused = QSqlDatabase();
            QSqlDatabase::removeDatabase(reuseName);
        }

        const QString connectionName = nextPgConnectionName();
        QSqlDatabase db =
            QSqlDatabase::addDatabase(QStringLiteral("QPSQL"), connectionName);
        db.setHostName(QString::fromStdString(options_.host));
        db.setPort(static_cast<int>(options_.port));
        db.setDatabaseName(QString::fromStdString(options_.databaseName));
        db.setUserName(QString::fromStdString(options_.user));
        db.setPassword(QString::fromStdString(options_.password));

        QStringList connectOptions;
        const std::uint32_t timeoutSec =
            options_.connectTimeoutMs == 0
                ? 0
                : (options_.connectTimeoutMs + 999) / 1000;
        if (timeoutSec > 0) {
            connectOptions << QStringLiteral("connect_timeout=%1").arg(timeoutSec);
        }
        if (!options_.sslMode.empty()) {
            connectOptions << QStringLiteral("sslmode=%1")
                                  .arg(QString::fromStdString(options_.sslMode));
        }
        if (!connectOptions.isEmpty()) {
            db.setConnectOptions(connectOptions.join(QLatin1Char(';')));
        }

        if (!db.open()) {
            const QString detail = db.lastError().text();
            db = QSqlDatabase();
            QSqlDatabase::removeDatabase(connectionName);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                --active_;
            }
            cv_.notify_one();
            setError(error, std::string("cannot connect to PostgreSQL: ") +
                                detail.toStdString());
            return nullptr;
        }
        return std::make_shared<PostgresConnectionLease>(
            shared_from_this(), self, connectionName, std::move(db));
    }

private:
    friend class PostgresConnectionLease;

    void recycle(QThread* owner, const QString& connectionName, bool broken) {
        bool cached = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!broken && idle_.size() < maxIdle_ &&
                idle_.find(owner) == idle_.end()) {
                idle_[owner] = connectionName;
                cached = true;
            }
            if (active_ > 0) {
                --active_;
            }
        }
        if (!cached) {
            QSqlDatabase::removeDatabase(connectionName);
        }
        cv_.notify_one();
    }

    PostgresStoreOptions options_;
    std::size_t maxActive_ = 1;
    std::size_t maxIdle_ = 1;
    std::size_t active_ = 0;
    std::map<QThread*, QString> idle_;
    std::mutex mutex_;
    std::condition_variable cv_;
};

inline PostgresConnectionLease::PostgresConnectionLease(
    std::shared_ptr<PostgresConnectionPool> pool,
    QThread* owner,
    const QString& connectionName,
    QSqlDatabase db)
    : pool_(std::move(pool)),
      owner_(owner),
      connectionName_(connectionName),
      db_(std::move(db)) {}

inline PostgresConnectionLease::~PostgresConnectionLease() {
    db_ = QSqlDatabase();
    pool_->recycle(owner_, connectionName_, broken_);
}

inline QSqlDatabase& PostgresConnectionLease::database() {
    if (!db_.isValid() || !db_.isOpen()) {
        broken_ = true;
    }
    return db_;
}

PostgresGroupDirectory::PostgresGroupDirectory(
    std::shared_ptr<PostgresConnectionPool> pool)
    : pool_(std::move(pool)) {}

std::shared_ptr<QSqlConnectionLease> PostgresGroupDirectory::acquireConnection(
    std::string* error) const {
    if (!pool_) {
        setError(error, "PostgreSQL connection pool is not available");
        return nullptr;
    }
    return pool_->acquire(error);
}

std::shared_ptr<GroupDirectory> PostgresGroupDirectory::open(
    const GroupStoreOptions& options, std::string* error) {
    const PostgresStoreOptions& pg = options.postgres;
    if (pg.host.empty()) {
        setError(error, "postgres host must not be empty");
        return nullptr;
    }
    if (pg.port == 0) {
        setError(error, "postgres port must not be zero");
        return nullptr;
    }
    if (pg.databaseName.empty()) {
        setError(error, "postgres database name must not be empty");
        return nullptr;
    }
    if (pg.user.empty()) {
        setError(error, "postgres user must not be empty");
        return nullptr;
    }
    if (!QSqlDatabase::isDriverAvailable(QStringLiteral("QPSQL"))) {
        setError(error,
                 "QPSQL driver is not available; install the Qt PostgreSQL "
                 "driver (qsqlpsql) and libpq runtime");
        return nullptr;
    }

    auto pool = std::make_shared<PostgresConnectionPool>(pg);
    auto directory = std::shared_ptr<PostgresGroupDirectory>(
        new PostgresGroupDirectory(std::move(pool)));
    if (!directory->finishOpen(options, error)) {
        return nullptr;
    }
    return directory;
}

bool PostgresGroupDirectory::initializeSchema(QSqlDatabase* db, std::string* error) {
    return createPostgresSchema(db, error);
}

bool PostgresGroupDirectory::isUniqueViolation(const QSqlError& error) const {
    const QString state = error.nativeErrorCode();
    if (state == QLatin1String("23505")) {
        return true;
    }
    const QString text = error.text() + error.databaseText();
    return text.contains(QLatin1String("duplicate key value violates unique constraint"),
                         Qt::CaseInsensitive) ||
           text.contains(QLatin1String("unique constraint"), Qt::CaseInsensitive);
}

bool PostgresGroupDirectory::acquireAllocationLock(QSqlDatabase* db,
                                                   const char* lockName,
                                                   std::string* error) {
    if (!db) {
        setError(error, "database is not available");
        return false;
    }
    qint64 key = 0;
    if (qstrcmp(lockName, "program_types") == 0) {
        key = kProgramTypeAllocationLockKey;
    } else if (qstrcmp(lockName, "groups") == 0) {
        key = kGroupAllocationLockKey;
    } else if (qstrcmp(lockName, "generic") == 0) {
        key = 0x53484D49LL;
    } else {
        setError(error, "unknown database allocation lock");
        return false;
    }
    QSqlQuery query(*db);
    query.prepare("SELECT pg_advisory_xact_lock(?)");
    query.addBindValue(static_cast<qlonglong>(key));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    return true;
}

} // namespace sc
