#pragma once

// A loopback TCP port that refuses connections for as long as the object lives.
//
// The port is bound but never listens, so a connect is refused and the system
// cannot hand the number to another program meanwhile (a port that was only
// listened on and closed again can be taken by a test running in parallel).
// Header-only: only tests that already link Qt Network include it.

#include <QHostAddress>
#include <QTcpSocket>

#include <memory>
#include <vector>

namespace fwtest {

class ClosedPort {
public:
    ClosedPort()
    {
        m_bound = m_socket->bind(QHostAddress::LocalHost, 0, QAbstractSocket::DontShareAddress);
#ifdef Q_OS_MACOS
        // GitHub's Apple Silicon Macs connected to some ports held this way
        // (the services tests saw a payload, a kernel log and a DPI
        // connection succeed). A port is kept once a connection to it is
        // refused; one that answers stays bound until another is found, so
        // the system does not hand it out again meanwhile.
        std::vector<std::unique_ptr<QTcpSocket>> answering;
        m_refuses = false;
        for (int attempt = 0; m_bound && attempt < 8; ++attempt) {
            if ((m_refuses = refuses(port())))
                break;
            answering.push_back(std::move(m_socket));
            m_socket = std::make_unique<QTcpSocket>();
            m_bound = m_socket->bind(QHostAddress::LocalHost, 0, QAbstractSocket::DontShareAddress);
        }
        // Some machines (GitHub's Apple Silicon runners) accept every loopback
        // connection and drop it at once: no port refuses there, and a test
        // of the "refused" wording can only be skipped (refusesConnections()).
#endif
    }
    ClosedPort(const ClosedPort&) = delete;
    ClosedPort& operator=(const ClosedPort&) = delete;

    // False when no port could be reserved; port() is then 0.
    bool isValid() const { return m_bound && m_socket->localPort() != 0; }
    quint16 port() const { return m_socket->localPort(); }
    // False on a machine where a connection to an unused port is accepted
    // and then dropped instead of refused; "nothing answers" still holds.
    bool refusesConnections() const { return m_refuses; }

private:
#ifdef Q_OS_MACOS
    static bool refuses(quint16 port)
    {
        QTcpSocket probe;
        probe.connectToHost(QHostAddress::LocalHost, port);
        const bool connected = probe.waitForConnected(2000);
        const bool refused = !connected && probe.error() == QAbstractSocket::ConnectionRefusedError;
        probe.abort();
        return refused;
    }
#endif

    std::unique_ptr<QTcpSocket> m_socket = std::make_unique<QTcpSocket>();
    bool m_bound = false;
    bool m_refuses = true;
};

// One such port for the whole run of a test program, for the many places that
// only need "nothing answers here". Never released: the system takes it back
// when the program ends. Call it on the test's main thread.
inline quint16 refusedPort()
{
    static const ClosedPort* const reserved = new ClosedPort;
    return reserved->port();
}

} // namespace fwtest
