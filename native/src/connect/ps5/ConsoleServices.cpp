#include "connect/ps5/ConsoleServices.h"

#include "connect/ps5/PayloadSender.h"

namespace fw::ps5 {

namespace {

// True when the error came from a server that answered (a web server that
// knows no /api/v1/version, an older Kraken Mount) rather than from a port
// nobody listens on.
bool answeredOverHttp(const Error& e)
{
    return e.code == ErrorCode::NotFound || e.code == ErrorCode::CorruptData || e.code == ErrorCode::ExternalToolFailed
        || e.code == ErrorCode::InvalidArgument || e.code == ErrorCode::AlreadyExists;
}

} // namespace

std::optional<MounterProbe> probeMounter(const ConsoleEndpoint& ep, int connectTimeoutMs, const CancellationToken& token, QString* why)
{
    smp::ApiOptions api;
    api.connectTimeoutMs = connectTimeoutMs;
    api.replyTimeoutMs = std::max(2000, connectTimeoutMs * 2);
    auto first = smp::version(ep.host, ep.smpApiPort, api, token);
    if (first.ok())
        return MounterProbe{first.value(), ep.smpApiPort};
    if (why)
        *why = first.error().message;
    if (first.error().isCancelled() || token.isCancelled() || ep.krakenApiPort == 0 || ep.krakenApiPort == ep.smpApiPort)
        return std::nullopt;
    // Kraken Mount: its /api/v1 routes on the web port (0.3.2 and later), else
    // its own /api/state (older builds), which also says its version.
    api.service = smp::mounterName(smp::Mounter::KrakenMount);
    auto kraken = smp::version(ep.host, ep.krakenApiPort, api, token);
    if (kraken.ok())
        return MounterProbe{kraken.value(), ep.krakenApiPort};
    if (kraken.error().isCancelled() || !answeredOverHttp(kraken.error()))
        return std::nullopt;
    auto state = smp::krakenState(ep.host, ep.krakenApiPort, api, token);
    if (!state.ok())
        return std::nullopt;
    smp::VersionInfo v;
    v.version = state->version;
    v.mounter = smp::Mounter::KrakenMount;
    return MounterProbe{v, ep.krakenApiPort};
}

ConsoleServices probeConsoleServices(const ConsoleEndpoint& ep, const ServiceProbeOptions& opt, const CancellationToken& token)
{
    ConsoleServices out;
    if (ep.host.trimmed().isEmpty())
        return out;
    auto tcp = [&](quint16 port, const QString& name, ServiceState& st) {
        st.checked = true;
        const Status s = probeTcpPort(ep.host, port, opt.connectTimeoutMs, name, token);
        st.reachable = s.ok();
        st.detail = s.ok() ? QStringLiteral("port %1").arg(port) : s.error().message;
    };
    if (opt.klog && !token.isCancelled())
        tcp(ep.klogPort, QStringLiteral("kernel log server"), out.klog);
    if (opt.installer && !token.isCancelled())
        tcp(ep.dpiPort, QStringLiteral("package installer"), out.installer);
    if (opt.shadowMount && !token.isCancelled()) {
        out.shadowMount.checked = true;
        ConsoleEndpoint probe = ep;
        if (!opt.kraken)
            probe.krakenApiPort = 0;
        QString why;
        if (auto m = probeMounter(probe, opt.connectTimeoutMs, token, &why)) {
            out.shadowMount.reachable = true;
            out.shadowMount.detail = m->version.version;
            out.smpVersion = m->version;
            out.mounterApiPort = m->port;
        } else {
            out.shadowMount.detail = why;
        }
    }
    return out;
}

} // namespace fw::ps5