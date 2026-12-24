#include "syncplayer/http/HttpServer.h"

#include <QHostAddress>
#include <QTcpServer>
#include <QTcpSocket>

#include <algorithm>
#include <cctype>
#include <sstream>
#include <vector>

namespace syncplayer::http {
namespace {

std::string lower(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

std::string trim(const std::string& value)
{
    const auto begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = value.find_last_not_of(" \t\r\n");
    return value.substr(begin, end - begin + 1);
}

const char* statusText(int status)
{
    switch (status) {
    case 200:
        return "OK";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 409:
        return "Conflict";
    case 429:
        return "Too Many Requests";
    case 500:
        return "Internal Server Error";
    case 503:
        return "Service Unavailable";
    default:
        return "Error";
    }
}

std::string jsonEscape(const std::string& value)
{
    std::string out;
    out.reserve(value.size() + 8);
    for (const char ch : value) {
        switch (ch) {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            out += ch;
            break;
        }
    }
    return out;
}

} // namespace

HttpResponse HttpResponse::json(int status, std::string body)
{
    HttpResponse response;
    response.status = status;
    response.contentType = "application/json";
    response.body = std::move(body);
    return response;
}

HttpServer::HttpServer(QObject* parent)
    : QObject(parent)
    , server_(new QTcpServer(this))
{
    connect(server_, &QTcpServer::newConnection, this, &HttpServer::handleNewConnection);
}

HttpServer::~HttpServer()
{
    close();
}

void HttpServer::setHandler(HttpHandler handler)
{
    handler_ = std::move(handler);
}

bool HttpServer::listen(const QString& address, quint16 port)
{
    close();
    QHostAddress bindAddress;
    if (address.isEmpty()) {
        bindAddress = QHostAddress(QHostAddress::LocalHost);
    } else if (!bindAddress.setAddress(address)) {
        errorText_ = QStringLiteral("invalid admin bind address: %1").arg(address);
        return false;
    }
    bool bound = false;
    for (int candidate = static_cast<int>(port); candidate <= 65535; ++candidate) {
        if (server_->listen(bindAddress, static_cast<quint16>(candidate))) {
            bound = true;
            break;
        }
        errorText_ = server_->errorString();
    }
    if (!bound) {
        return false;
    }
    errorText_.clear();
    return true;
}

void HttpServer::close()
{
    if (server_ == nullptr) {
        return;
    }
    server_->close();
    // 先断开信号再 abort/删除，避免 disconnected 回调在遍历期间修改缓冲区表。
    std::vector<QTcpSocket*> sockets;
    sockets.reserve(buffers_.size());
    for (auto& entry : buffers_) {
        sockets.push_back(entry.first);
    }
    buffers_.clear();
    for (QTcpSocket* socket : sockets) {
        socket->disconnect(this);
        socket->abort();
        socket->deleteLater();
    }
}

quint16 HttpServer::port() const
{
    return server_ == nullptr ? 0 : server_->serverPort();
}

bool HttpServer::isListening() const
{
    return server_ != nullptr && server_->isListening();
}

void HttpServer::handleNewConnection()
{
    while (server_->hasPendingConnections()) {
        QTcpSocket* socket = server_->nextPendingConnection();
        if (socket == nullptr) {
            continue;
        }
        buffers_[socket] = std::string();
        connect(socket, &QTcpSocket::readyRead, this,
                [this, socket] { handleReadyRead(socket); });
        connect(socket, &QTcpSocket::disconnected, this,
                [this, socket] { handleDisconnected(socket); });
    }
}

void HttpServer::handleDisconnected(QTcpSocket* socket)
{
    buffers_.erase(socket);
    socket->deleteLater();
}

void HttpServer::handleReadyRead(QTcpSocket* socket)
{
    const auto found = buffers_.find(socket);
    if (found == buffers_.end()) {
        return;
    }
    std::string& buffer = found->second;
    buffer.append(socket->readAll().toStdString());
    if (buffer.size() > kMaxRequestBytes) {
        respondError(socket, 400, "RequestTooLarge", "request exceeds 1 MiB limit");
        return;
    }

    const std::size_t headerEnd = buffer.find("\r\n\r\n");
    if (headerEnd == std::string::npos) {
        return;
    }

    HttpRequest request;
    request.peerAddress = socket->peerAddress().toString().toStdString();

    std::istringstream headerStream(buffer.substr(0, headerEnd));
    std::string requestLine;
    if (!std::getline(headerStream, requestLine)) {
        respondError(socket, 400, "BadRequest", "missing request line");
        return;
    }
    if (!requestLine.empty() && requestLine.back() == '\r') {
        requestLine.pop_back();
    }
    std::istringstream lineStream(requestLine);
    std::string version;
    if (!(lineStream >> request.method >> request.target >> version)) {
        respondError(socket, 400, "BadRequest", "malformed request line");
        return;
    }
    if (version.rfind("HTTP/1.", 0) != 0) {
        respondError(socket, 400, "BadRequest", "unsupported HTTP version");
        return;
    }

    const std::size_t queryPos = request.target.find('?');
    if (queryPos == std::string::npos) {
        request.path = request.target;
    } else {
        request.path = request.target.substr(0, queryPos);
        request.query = request.target.substr(queryPos + 1);
    }

    std::string headerLine;
    while (std::getline(headerStream, headerLine)) {
        if (!headerLine.empty() && headerLine.back() == '\r') {
            headerLine.pop_back();
        }
        const std::size_t colon = headerLine.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        request.headers[lower(trim(headerLine.substr(0, colon)))] = trim(headerLine.substr(colon + 1));
    }

    std::size_t contentLength = 0;
    const auto lengthIt = request.headers.find("content-length");
    if (lengthIt != request.headers.end()) {
        try {
            contentLength = static_cast<std::size_t>(std::stoull(lengthIt->second));
        } catch (...) {
            respondError(socket, 400, "BadRequest", "invalid Content-Length");
            return;
        }
    }
    const std::size_t bodyStart = headerEnd + 4;
    if (buffer.size() < bodyStart + contentLength) {
        return;
    }
    request.body = buffer.substr(bodyStart, contentLength);

    HttpResponse response;
    if (!handler_) {
        response = HttpResponse::json(503,
                                      "{\"code\":\"Unavailable\",\"message\":\"no handler\"}");
    } else {
        try {
            response = handler_(request);
        } catch (...) {
            response = HttpResponse::json(
                500, "{\"code\":\"Internal\",\"message\":\"handler exception\"}");
        }
    }
    respond(socket, response);
}

void HttpServer::respondError(QTcpSocket* socket, int status, const std::string& code,
                              const std::string& message)
{
    HttpResponse response = HttpResponse::json(
        status, "{\"code\":\"" + jsonEscape(code) + "\",\"message\":\"" +
                    jsonEscape(message) + "\"}");
    respond(socket, response);
}

void HttpServer::respond(QTcpSocket* socket, const HttpResponse& response)
{
    buffers_.erase(socket);
    std::string head;
    head += "HTTP/1.1 ";
    head += std::to_string(response.status);
    head += ' ';
    head += statusText(response.status);
    head += "\r\nContent-Type: ";
    head += response.contentType;
    head += "\r\nContent-Length: ";
    head += std::to_string(response.body.size());
    head += "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";

    socket->write(head.data(), static_cast<qint64>(head.size()));
    if (!response.body.empty()) {
        socket->write(response.body.data(), static_cast<qint64>(response.body.size()));
    }
    socket->disconnectFromHost();
}

} // namespace syncplayer::http
