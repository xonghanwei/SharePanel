#pragma once

#include <QObject>
#include <QString>

#include <cstddef>
#include <functional>
#include <map>
#include <string>

class QTcpServer;
class QTcpSocket;

namespace syncplayer::http {

struct HttpRequest {
    std::string method;
    std::string target;
    std::string path;
    std::string query;
    std::map<std::string, std::string> headers;
    std::string body;
    std::string peerAddress;
};

struct HttpResponse {
    int status = 200;
    std::string contentType = "application/json";
    std::string body;

    static HttpResponse json(int status, std::string body);
};

using HttpHandler = std::function<HttpResponse(const HttpRequest&)>;

// 极简 HTTP/1.1 管理接口适配器：单请求单响应（Connection: close），
// 只服务于本机/内网管理面，不实现 TLS、分块传输和长连接。
class HttpServer : public QObject {
    Q_OBJECT

public:
    explicit HttpServer(QObject* parent = nullptr);
    ~HttpServer() override;

    void setHandler(HttpHandler handler);

    bool listen(const QString& address, quint16 port);
    void close();
    quint16 port() const;
    bool isListening() const;
    QString errorText() const { return errorText_; }

private:
    void handleNewConnection();
    void handleReadyRead(QTcpSocket* socket);
    void handleDisconnected(QTcpSocket* socket);
    void respond(QTcpSocket* socket, const HttpResponse& response);
    void respondError(QTcpSocket* socket, int status, const std::string& code,
                      const std::string& message);

    QTcpServer* server_ = nullptr;
    HttpHandler handler_;
    std::map<QTcpSocket*, std::string> buffers_;
    QString errorText_;

    static constexpr std::size_t kMaxRequestBytes = 1u << 20;
};

} // namespace syncplayer::http
