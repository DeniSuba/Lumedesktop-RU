#pragma once
#include <atomic>
#include <string>

namespace lume::platform::windows::ui_language {
// The shell updates this on the UI thread. Widgets may paint on other threads.
inline std::atomic<bool> russian{false};

inline const wchar_t* Text(const wchar_t* original, const wchar_t* translated) {
    return russian.load() ? translated : original;
}

inline constexpr const wchar_t* Weekdays[] = {
    L"Воскресенье", L"Понедельник", L"Вторник", L"Среда", L"Четверг", L"Пятница", L"Суббота"
};
inline constexpr const wchar_t* ShortDays[] = {L"Вс", L"Пн", L"Вт", L"Ср", L"Чт", L"Пт", L"Сб"};
inline constexpr const wchar_t* Months[] = {
    L"Январь", L"Февраль", L"Март", L"Апрель", L"Май", L"Июнь",
    L"Июль", L"Август", L"Сентябрь", L"Октябрь", L"Ноябрь", L"Декабрь"
};
inline constexpr const wchar_t* DateMonths[] = {
    L"января", L"февраля", L"марта", L"апреля", L"мая", L"июня",
    L"июля", L"августа", L"сентября", L"октября", L"ноября", L"декабря"
};

inline std::wstring RussianDate(int day, int month, int year = 0) {
    auto result = std::to_wstring(day) + L" " + DateMonths[month - 1];
    if (year) result += L" " + std::to_wstring(year) + L" г.";
    return result;
}
}
