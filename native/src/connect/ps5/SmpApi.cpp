#include "connect/ps5/SmpApi.h"

#include "connect/ps5/SocketWait.h"

#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTcpSocket>

#include <algorithm>

namespace fw::ps5::smp {

using detail::WaitResult;
using detail::waitUntil;

namespace {

struct Head {
    bool done = false;
    int status = 0;
    qint64 contentLength = -1;
    bool chunked = false;
    qsizetype bodyStart = 0;
};

Head parseHead(const QByteArray& buf)
{
    Head h;
    const qsizetype end = buf.indexOf("\r\n\r\n");
    if (end < 0)
        return h;
    h.done = true;
    h.bodyStart = end + 4;
    const QList<QByteArray> lines = buf.left(end).split('\n');
    if (!lines.isEmpty()) {
        const QList<QByteArray> parts = lines.front().trimmed().split(' ');
        if (parts.size() >= 2)
            h.status = parts.at(1).toInt();
    }
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const QByteArray l = lines.at(i).trimmed();
        const qsizetype colon = l.indexOf(':');
        if (colon < 0)
            continue;
        const QByteArray k = l.left(colon).trimmed().toLower();
        const QByteArray v = l.mid(colon + 1).trimmed();
        if (k == "content-length")
            h.contentLength = v.toLongLong();
        else if (k == "transfer-encoding" && v.toLower().contains("chunked"))
            h.chunked = true;
    }
    return h;
}

bool decodeChunked(const QByteArray& raw, QByteArray* out)
{
    QByteArray body;
    qsizetype pos = 0;
    while (true) {
        const qsizetype nl = raw.indexOf("\r\n", pos);
        if (nl < 0)
            return false;
        bool ok = false;
        const qint64 n = raw.mid(pos, nl - pos).split(';').front().trimmed().toLongLong(&ok, 16);
        // A negative or absurd size (a hostile or broken peer) must not loop or allocate without bound.
        if (!ok || n < 0 || n > 64LL * 1024 * 1024)
            return false;
        pos = nl + 2;
        if (n == 0) {
            *out = body;
            return true;
        }
        if (qint64(raw.size()) - qint64(pos) < n + 2)
            return false;
        body += raw.mid(pos, n);
        pos += n + 2;
    }
}

qint64 number(const QJsonObject& o, const char* key, qint64 fallback = -1)
{
    const QJsonValue v = o.value(QLatin1String(key));
    if (v.isDouble())
        return qint64(v.toDouble());
    if (v.isString()) {
        bool ok = false;
        const qint64 n = v.toString().toLongLong(&ok);
        return ok ? n : fallback;
    }
    return fallback;
}

QString text(const QJsonObject& o, const char* key)
{
    const QJsonValue v = o.value(QLatin1String(key));
    if (v.isString())
        return v.toString();
    if (v.isDouble())
        return QString::number(qint64(v.toDouble()));
    return {};
}

} // namespace

namespace {

// One HTTP request on a connection of its own. `body` is sent with POST;
// GET sends none. POST replies must carry "status": 0; GET replies only when
// they have a "status" at all (Kraken Mount's own routes have none).
Result<ApiReply> exchange(const QByteArray& method, const QString& host, quint16 port, const QString& path, const QByteArray& body,
                          const ApiOptions& opt, const CancellationToken& token)
{
    if (host.trimmed().isEmpty())
        return Error(ErrorCode::InvalidArgument, QStringLiteral("No console address."));
    const bool post = method == "POST";
    const QString who = opt.service.isEmpty() ? QStringLiteral("ShadowMount+") : opt.service;
    QTcpSocket s;
    FW_TRY(detail::connectSocket(s, host.trimmed(), port, opt.connectTimeoutMs, token, QStringLiteral("%1 API").arg(who)));
    QByteArray req = method + ' ' + path.toUtf8() + " HTTP/1.1\r\nHost: " + host.trimmed().toUtf8() + ':' + QByteArray::number(port)
                   + "\r\nAccept: application/json\r\nConnection: close\r\n";
    if (post)
        req += "Content-Type: application/json\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body;
    else
        req += "\r\n";
    s.write(req);
    s.flush();
    // The largest real answer is the log tail; whatever sends more is not the
    // API and must not grow the buffer (or reset the idle timer) for ever.
    constexpr qsizetype kMaxReplyBytes = 4 * 1024 * 1024;
    QByteArray buf;
    QElapsedTimer idle;
    idle.start();
    while (true) {
        if (s.bytesAvailable() > 0) {
            buf += s.readAll();
            idle.restart();
            if (buf.size() > kMaxReplyBytes) {
                s.abort();
                return Error(ErrorCode::CorruptData,
                             QStringLiteral("The answer on the %1 API port is not from %1. Check the "
                                            "API port in Settings.").arg(who));
            }
        }
        const Head h = parseHead(buf);
        const bool closed = s.state() != QAbstractSocket::ConnectedState && s.bytesAvailable() == 0;
        if (h.done) {
            const QByteArray raw = buf.mid(h.bodyStart);
            QByteArray content;
            bool complete = false;
            if (h.chunked)
                complete = decodeChunked(raw, &content);
            else if (h.contentLength >= 0) {
                complete = raw.size() >= h.contentLength;
                content = raw.left(h.contentLength);
            } else if (closed) {
                complete = true;
                content = raw;
            }
            if (complete) {
                s.abort();
                ApiReply r;
                r.httpStatus = h.status;
                QJsonParseError perr{};
                const QJsonDocument doc = QJsonDocument::fromJson(content, &perr);
                if (perr.error != QJsonParseError::NoError || !doc.isObject())
                    return Error(ErrorCode::CorruptData, QStringLiteral("The %1 API sent a reply that is not JSON (HTTP %2).").arg(who).arg(h.status),
                                 QString::fromUtf8(content.left(200)));
                r.body = doc.object();
                const bool statusBad = post || r.body.contains(QStringLiteral("status")) ? r.status() != 0 : false;
                if (h.status < 200 || h.status >= 300 || statusBad) {
                    const QString why = r.error().isEmpty() ? QStringLiteral("status %1").arg(r.status()) : r.error();
                    const ErrorCode code = h.status == 404 ? ErrorCode::NotFound
                                         : h.status == 409 ? ErrorCode::AlreadyExists
                                         : h.status == 400 ? ErrorCode::InvalidArgument
                                                           : ErrorCode::ExternalToolFailed;
                    return Error(code, QStringLiteral("%1 refused %2: %3").arg(who, path, why),
                                 QStringLiteral("HTTP %1 %2").arg(h.status).arg(QString::fromUtf8(content.left(300))));
                }
                return r;
            }
        }
        if (closed)
            return Error(ErrorCode::IoError, QStringLiteral("The %1 API closed the connection without an answer.").arg(who));
        const WaitResult w = waitUntil(
            [&] { return s.bytesAvailable() > 0 || s.state() != QAbstractSocket::ConnectedState; }, 200, token, {&s});
        if (w == WaitResult::Cancelled) {
            s.abort();
            return Error::cancelled();
        }
        if (w == WaitResult::Timeout && idle.elapsed() >= opt.replyTimeoutMs) {
            s.abort();
            return Error(ErrorCode::Timeout, QStringLiteral("The %1 API did not answer within %2 s.").arg(who).arg(opt.replyTimeoutMs / 1000));
        }
    }
}

QString withoutV(const QString& version)
{
    const QString v = version.trimmed();
    return v.size() > 1 && (v.front() == u'v' || v.front() == u'V') && v.at(1).isDigit() ? v.mid(1) : v;
}

} // namespace

QString mounterName(Mounter mounter)
{
    switch (mounter) {
    case Mounter::ShadowMountPlus: return QStringLiteral("ShadowMount+");
    case Mounter::KrakenMount: return QStringLiteral("Kraken Mount");
    case Mounter::None: break;
    }
    return {};
}

QString VersionInfo::label() const
{
    return version.isEmpty() ? mounterName(mounter) : QStringLiteral("%1 %2").arg(mounterName(mounter), version);
}

Result<ApiReply> call(const QString& host, quint16 port, const QString& path, const QJsonObject& request,
                      const ApiOptions& opt, const CancellationToken& token)
{
    const QByteArray body = QJsonDocument(request).toJson(QJsonDocument::Compact);
    if (body.size() > 4096)
        return Error(ErrorCode::InvalidArgument, QStringLiteral("The %1 API accepts at most 4096 bytes per request.")
                                                     .arg(opt.service.isEmpty() ? QStringLiteral("ShadowMount+") : opt.service));
    return exchange("POST", host, port, path, body, opt, token);
}

Result<ApiReply> get(const QString& host, quint16 port, const QString& path, const ApiOptions& opt, const CancellationToken& token)
{
    return exchange("GET", host, port, path, {}, opt, token);
}

Result<VersionInfo> parseVersionReply(const QJsonObject& body, const QString& service)
{
    VersionInfo v;
    v.version = text(body, "shadowmount_version");
    if (v.version.isEmpty()) {
        v.version = withoutV(text(body, "kraken_mount_version"));
        if (!v.version.isEmpty())
            v.mounter = Mounter::KrakenMount;
    }
    v.apiVersion = int(number(body, "api_version", 0));
    for (const QJsonValue& c : body.value(QStringLiteral("capabilities")).toArray())
        v.capabilities << c.toString();
    if (v.version.isEmpty())
        return Error(ErrorCode::CorruptData, QStringLiteral("The %1 API did not say its version.").arg(service));
    return v;
}

Result<VersionInfo> version(const QString& host, quint16 port, const ApiOptions& opt, const CancellationToken& token)
{
    FW_TRY_ASSIGN(ApiReply r, call(host, port, QStringLiteral("/api/v1/version"), {}, opt, token));
    return parseVersionReply(r.body, opt.service.isEmpty() ? QStringLiteral("ShadowMount+") : opt.service);
}

Result<std::vector<StorageItem>> storage(const QString& host, quint16 port, const ApiOptions& opt, const CancellationToken& token)
{
    FW_TRY_ASSIGN(ApiReply r, call(host, port, QStringLiteral("/api/v1/storage"), {}, opt, token));
    std::vector<StorageItem> out;
    // The mounted filesystems: the array whose items carry "mount_point"
    // (the docs do not name it; "destinations" is the copy-target list).
    QJsonArray items;
    for (auto it = r.body.begin(); it != r.body.end(); ++it) {
        if (!it.value().isArray() || it.key() == u"destinations")
            continue;
        const QJsonArray a = it.value().toArray();
        if (!a.isEmpty() && a.first().toObject().contains(QStringLiteral("mount_point"))) {
            items = a;
            break;
        }
    }
    for (const QJsonValue& v : items) {
        const QJsonObject o = v.toObject();
        StorageItem i;
        i.mountPoint = text(o, "mount_point");
        if (i.mountPoint.isEmpty())
            i.mountPoint = text(o, "path");
        i.source = text(o, "source");
        i.filesystem = text(o, "filesystem");
        i.mountId = text(o, "mount_id");
        i.totalBytes = number(o, "total_bytes");
        i.availableBytes = number(o, "available_bytes");
        if (i.availableBytes < 0)
            i.availableBytes = number(o, "free_bytes");
        i.ejectable = o.value(QStringLiteral("ejectable")).toBool(false);
        i.readOnly = o.value(QStringLiteral("read_only")).toBool(false);
        if (!i.mountPoint.isEmpty())
            out.push_back(i);
    }
    return out;
}

const StorageItem* storageFor(const std::vector<StorageItem>& items, const QString& remotePath)
{
    const StorageItem* best = nullptr;
    for (const StorageItem& i : items) {
        const QString mp = i.mountPoint.endsWith(u'/') && i.mountPoint.size() > 1 ? i.mountPoint.chopped(1) : i.mountPoint;
        const bool inside = remotePath == mp || remotePath.startsWith(mp == u"/" ? mp : mp + u'/');
        if (inside && (!best || mp.size() > best->mountPoint.size()))
            best = &i;
    }
    return best;
}

Result<qint64> eject(const QString& host, quint16 port, const StorageItem& item, const ApiOptions& opt, const CancellationToken& token)
{
    if (!item.ejectable)
        return Error(ErrorCode::InvalidArgument, QStringLiteral("%1 cannot be ejected (only USB drives can).").arg(item.mountPoint));
    QJsonObject req{{QStringLiteral("path"), item.mountPoint}, {QStringLiteral("source"), item.source}, {QStringLiteral("mount_id"), item.mountId}};
    FW_TRY_ASSIGN(ApiReply r, call(host, port, QStringLiteral("/api/v1/storage/eject"), req, opt, token));
    const qint64 id = number(r.body, "job_id", -1);
    if (id < 0)
        return Error(ErrorCode::CorruptData, QStringLiteral("ShadowMount+ accepted the eject but sent no job id."));
    return id;
}

JobStatus parseJobStatus(const QJsonObject& o)
{
    JobStatus s;
    QString state = text(o, "state");
    if (state.isEmpty())
        state = text(o, "phase");
    if (state.isEmpty())
        state = text(o, "result");
    s.state = state;
    const QString reason = text(o, "result_error_reason").isEmpty() ? text(o, "error_reason") : text(o, "result_error_reason");
    QString err = text(o, "result_error");
    if (!reason.isEmpty())
        err = err.isEmpty() ? reason : QStringLiteral("%1 (%2)").arg(err, reason);
    s.error = err;
    const QString src = text(o, "blocking_source"), dst = text(o, "blocking_target");
    if (!src.isEmpty() || !dst.isEmpty())
        s.blocking = dst.isEmpty() ? src : QStringLiteral("%1 → %2").arg(src, dst);
    const QString low = (state + u' ' + reason).toLower();
    // A named error decides, wherever the reply carries it: "completed" next
    // to a result_error must never read as "safe to unplug". Zero and "none"
    // are how an API says "no error".
    const QString rawError = text(o, "result_error").trimmed().toLower();
    const bool namedError = !rawError.isEmpty() && rawError != u"0" && rawError != u"none" && rawError != u"ok"
                         && rawError != u"null" && rawError != u"success";
    const QString bad = low + u' ' + text(o, "result").toLower() + u' ' + (namedError ? rawError : QString());
    s.unconfirmed = bad.contains(QLatin1String("usb_eject_unconfirmed"));
    const bool failed = bad.contains(QLatin1String("fail")) || bad.contains(QLatin1String("error")) || bad.contains(QLatin1String("cancel"))
                      || bad.contains(QLatin1String("busy")) || s.unconfirmed || namedError;
    s.succeeded = !failed && (low.contains(QLatin1String("completed")) || low.contains(QLatin1String("done")) || low.contains(QLatin1String("success")));
    s.finished = s.succeeded || failed || o.value(QStringLiteral("finished")).toBool(false) || o.value(QStringLiteral("active")) == QJsonValue(false);
    return s;
}

Result<JobStatus> jobStatus(const QString& host, quint16 port, qint64 jobId, const ApiOptions& opt, const CancellationToken& token)
{
    FW_TRY_ASSIGN(ApiReply r, call(host, port, QStringLiteral("/api/v1/games/storage/status"), {{QStringLiteral("job_id"), jobId}}, opt, token));
    return parseJobStatus(r.body);
}

QString logText(const QJsonObject& o)
{
    for (const char* k : {"log", "text", "content", "data", "tail", "lines"}) {
        const QJsonValue v = o.value(QLatin1String(k));
        if (v.isString())
            return v.toString();
        if (v.isArray()) {
            QStringList lines;
            for (const QJsonValue& l : v.toArray())
                lines << l.toString();
            return lines.join(u'\n');
        }
    }
    // Unknown shape: the longest string value.
    QString best;
    for (auto it = o.begin(); it != o.end(); ++it)
        if (it.value().isString() && it.value().toString().size() > best.size())
            best = it.value().toString();
    return best;
}

Result<QString> debugLog(const QString& host, quint16 port, int maxBytes, const ApiOptions& opt, const CancellationToken& token)
{
    FW_TRY_ASSIGN(ApiReply r, call(host, port, QStringLiteral("/api/v1/debug-log"),
                                   {{QStringLiteral("max_bytes"), std::clamp(maxBytes, 1024, 256 * 1024)}}, opt, token));
    return logText(r.body);
}

Result<QString> kernelLog(const QString& host, quint16 port, int maxBytes, const ApiOptions& opt, const CancellationToken& token)
{
    FW_TRY_ASSIGN(ApiReply r, call(host, port, QStringLiteral("/api/v1/kernel-log"),
                                   {{QStringLiteral("max_bytes"), std::clamp(maxBytes, 1024, 256 * 1024)}}, opt, token));
    return logText(r.body);
}

Result<QJsonObject> settings(const QString& host, quint16 port, const ApiOptions& opt, const CancellationToken& token)
{
    FW_TRY_ASSIGN(ApiReply r, call(host, port, QStringLiteral("/api/v1/settings"), {}, opt, token));
    return r.body;
}

bool isKrakenStateReply(const QJsonObject& o)
{
    return o.contains(QStringLiteral("version"))
        && (o.value(QStringLiteral("games")).isArray() || o.value(QStringLiteral("drives")).isArray());
}

KrakenState parseKrakenState(const QJsonObject& o)
{
    KrakenState s;
    s.version = withoutV(text(o, "version"));
    for (const QJsonValue& v : o.value(QStringLiteral("drives")).toArray()) {
        const QJsonObject d = v.toObject();
        StorageItem i;
        i.mountPoint = text(d, "mount");
        if (i.mountPoint.isEmpty())
            i.mountPoint = text(d, "mount_point");
        i.source = text(d, "label");
        i.filesystem = text(d, "kind");
        i.totalBytes = number(d, "total");
        i.availableBytes = number(d, "free");
        i.ejectable = d.value(QStringLiteral("ejectable")).toBool(false);
        if (!i.mountPoint.isEmpty())
            s.drives.push_back(i);
    }
    return s;
}

Result<KrakenState> krakenState(const QString& host, quint16 port, const ApiOptions& optIn, const CancellationToken& token)
{
    ApiOptions opt = optIn;
    if (opt.service == u"ShadowMount+")
        opt.service = mounterName(Mounter::KrakenMount);
    FW_TRY_ASSIGN(ApiReply r, get(host, port, QStringLiteral("/api/state"), opt, token));
    if (!isKrakenStateReply(r.body))
        return Error(ErrorCode::CorruptData, QStringLiteral("The answer on port %1 is not from Kraken Mount.").arg(port));
    return parseKrakenState(r.body);
}

Result<std::vector<StorageItem>> mounterStorage(const QString& host, quint16 port, Mounter mounter, const ApiOptions& opt,
                                                const CancellationToken& token)
{
    switch (mounter) {
    case Mounter::ShadowMountPlus: return storage(host, port, opt, token);
    case Mounter::KrakenMount: {
        FW_TRY_ASSIGN(KrakenState s, krakenState(host, port, opt, token));
        return s.drives;
    }
    case Mounter::None: break;
    }
    return Error(ErrorCode::NotFound, QStringLiteral("No mounter API answered."));
}

} // namespace fw::ps5::smp
