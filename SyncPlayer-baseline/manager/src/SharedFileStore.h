#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>

namespace syncplayer::manager {

// 管理端共享文件库：客户端可上传/下载，管理窗口可直接导入。
class SharedFileStore {
public:
    explicit SharedFileStore(QString root);

    bool ensure(QString* error) const;
    QString root() const { return root_; }

    // 相对路径 -> 绝对路径；拒绝绝对路径与越界路径。
    QString resolve(const QString& relative, QString* error) const;
    QJsonObject list() const;
    // 复制外部文件入库，返回相对路径。
    QString importFile(const QString& sourcePath, QString* error) const;
    bool writeChunk(const QString& relative, qint64 offset, const QByteArray& data,
                    QString* error) const;
    QByteArray readChunk(const QString& relative, qint64 offset, int length,
                         QString* error) const;
    bool remove(const QString& relative, QString* error) const;

private:
    QString root_;
};

} // namespace syncplayer::manager
