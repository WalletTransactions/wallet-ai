// Нормализация описания операции в pattern продавца (statement-categorization)
// и отпечаток строки (statement-extraction, D8).
#pragma once

#include <string>

namespace stmt {

// «Yandex*Go  MOSCOW RUS 4021» → «YANDEX*GO»: верхний регистр, без номеров
// карт и терминалов (4+ цифр подряд), без города и страны в конце, пробелы
// схлопнуты, без «WWW.» и доменного окончания («WWW.VOLI.ME» → «VOLI»).
std::string pattern_of(const std::string& description);

// Прежняя нормализация, с доменом. Только для отпечатка строки: он сравнивается
// с записанными раньше (statement_imported), менять её нельзя — старые выписки
// перестанут узнаваться как «уже импортировано».
std::string legacy_pattern(const std::string& description);

// legacy_pattern → pattern_of без исходного описания: пересчёт сохранённых
// правил. Идемпотентна.
std::string rule_pattern(const std::string& legacy);

// sha256(wallet_uuid|date|amount|dir|pattern|k), hex; k — номер среди
// одинаковых в импорте (две покупки кофе за день — разные строки).
std::string fingerprint(const std::string& wallet_uuid, const std::string& date, const std::string& amount,
                        const std::string& dir, const std::string& pattern, int k);

// UUID v5 от отпечатка в пространстве имён импорта выписок: повторная
// загрузка той же выписки даёт тот же uuid операции.
std::string op_uuid(const std::string& fingerprint);

} // namespace stmt
