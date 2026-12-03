#include "app/services/LiveKlog.h"

namespace fw::services {

namespace {

struct Source {
    const QObject* owner = nullptr;
    KlogLinesFn fn;
};

Source& source()
{
    static Source s;
    return s;
}

} // namespace

void setLiveKlogSource(const QObject* owner, KlogLinesFn fn)
{
    source() = {owner, std::move(fn)};
}

void clearLiveKlogSource(const QObject* owner)
{
    if (source().owner == owner)
        source() = {};
}

QStringList liveKlogLines()
{
    const Source& s = source();
    return s.fn ? s.fn() : QStringList();
}

} // namespace fw::services
