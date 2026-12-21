// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <QDateTime>
#include <algorithm>

// Local hour and calendar position for per-frame use. QDateTime's local-time conversion goes through
// the C library's time-zone code on every call (noticeable at 60 Hz on several threads),
// so the UTC offset and date are looked up at most once a minute per thread; the hour
// comes from the epoch clock plus that offset.
class LocalClock {
public:
    static double hour() { return state().hour(); }
    // Calendar position as the console computes it (0x02010900): month 1-12 plus the elapsed
    // share of that month, so the background blends into the next month's colour. 29 February
    // counts as the 28th; the days table has no leap years.
    static double month() { state().hour(); return state().month; }
    static double month(const QDate& date) {
        constexpr int days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
        const int length = days[date.month() - 1], day = std::min(date.day(),length);
        return 1.0 + double(float(date.month() - 1) + float(day - 1) / float(length));
    }
private:
    struct State {
        qint64 refreshAt = 0, offsetMs = 0;
        double month = 1;
        double hour() {
            const auto now = QDateTime::currentMSecsSinceEpoch();
            if (now >= refreshAt) {
                const auto local = QDateTime::fromMSecsSinceEpoch(now);
                offsetMs = qint64(local.offsetFromUtc()) * 1000;
                month = LocalClock::month(local.date());
                refreshAt = now + 60'000;
            }
            constexpr qint64 day = 86'400'000;
            return double(((now + offsetMs) % day + day) % day) / 3.6e6;
        }
    };
    static State& state() { static thread_local State s; return s; }
};
