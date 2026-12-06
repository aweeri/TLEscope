#ifndef EPOCH_MATH_H
#define EPOCH_MATH_H

// Linear arithmetic for the packed YYYYDDD.FFFF epoch format.
// Packed epochs are monotonic but not linear: a year boundary can read as
// ~635 days. All math converts to days since the Unix epoch first and back
// afterwards. Header-only and dependency-free (only <math.h>).

#include <math.h>

/** Gregorian leap-year test (divisible by 4, except centuries, except 400s) */
inline bool epoch_math_is_leap_year(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

/** number of days in a full year (365 or 366) */
inline int epoch_math_days_in_year(int year)
{
    return epoch_math_is_leap_year(year) ? 366 : 365;
}

/** whole days from 1970-01-01 to Jan 1 of `year` (negative before 1970) */
inline double epoch_math_days_to_year_start(int year)
{
    /* leap days in [1970, year) == L(year - 1) - L(1969), no loop needed */
    const long long y = (long long)year - 1;
    const long long leaps_to_year = (y / 4) - (y / 100) + (y / 400);
    const long long leaps_to_1970 = (1969 / 4) - (1969 / 100) + (1969 / 400);

    return (double)((long long)(year - 1970) * 365LL + (leaps_to_year - leaps_to_1970));
}

/** packed epoch -> Unix seconds (linear, leap-aware); out-of-range days are carried */
inline double epoch_math_epoch_to_unix(double epoch)
{
    int year = (int)floor(epoch / 1000.0);
    double day_of_year = epoch - (double)year * 1000.0; /* 1.0 == Jan 1 */

    /* carry pathological inputs (day 366.x in a common year, day < 1) */
    while (day_of_year >= (double)epoch_math_days_in_year(year) + 1.0)
    {
        day_of_year -= epoch_math_days_in_year(year);
        year++;
    }
    while (day_of_year < 1.0)
    {
        year--;
        day_of_year += epoch_math_days_in_year(year);
    }

    return (epoch_math_days_to_year_start(year) + (day_of_year - 1.0)) * 86400.0;
}

/** Unix seconds -> packed epoch (inverse of epoch_math_epoch_to_unix) */
inline double epoch_math_unix_to_epoch(double unix_seconds)
{
    const double days = unix_seconds / 86400.0;

    /* 365.2425 days/year is a close first guess; the loop only nudges a year or two */
    int year = 1970 + (int)floor(days / 365.2425);
    for (int iter = 0; iter < 16; iter++)
    {
        const double jan1 = epoch_math_days_to_year_start(year);
        const double next_jan1 = epoch_math_days_to_year_start(year + 1);
        if (days < jan1)
        {
            year--;
            continue;
        }
        if (days >= next_jan1)
        {
            year++;
            continue;
        }
        break;
    }

    const double jan1 = epoch_math_days_to_year_start(year);
    return (double)year * 1000.0 + (days - jan1) + 1.0;
}

/** true elapsed seconds from `from` to `to`; negative when `to` is earlier */
inline double epoch_delta_seconds(double from, double to)
{
    return epoch_math_epoch_to_unix(to) - epoch_math_epoch_to_unix(from);
}

/** add true seconds to a packed epoch, returning a normalized packed epoch */
inline double epoch_add_seconds(double epoch, double seconds)
{
    return epoch_math_unix_to_epoch(epoch_math_epoch_to_unix(epoch) + seconds);
}

/** interpolate between two packed epochs in linear time space (t in [0, 1]) */
inline double epoch_lerp(double a, double b, double t)
{
    const double ua = epoch_math_epoch_to_unix(a);
    const double ub = epoch_math_epoch_to_unix(b);
    return epoch_math_unix_to_epoch(ua + (ub - ua) * t);
}

#endif // EPOCH_MATH_H
