// Правила строк выписки (openspec/changes/add-statement-transfers): категория,
// перевод на кошелёк или игнор по продавцу, номеру счёта или типу CSV.
#pragma once

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "statement/repo.hpp"

namespace stmt {

// Последние 4 цифры самого длинного числа из 6+ цифр подряд (договор, счёт);
// числа с дробной частью — суммы, не номера. Пусто — номера нет.
std::string ref_of(const std::vector<std::string>& texts);

// На что правило может указывать: живые категории и кошельки пользователя.
struct RuleTargets {
    std::set<std::string> categories;
    std::map<std::string, std::string> wallets; // uuid → код валюты
    std::string import_wallet;
    std::string import_currency;
};

// Второй кошелёк строки. Прежний результат сверки к новой паре не относится.
void set_counter(RowRec& r, const std::string& wallet, const std::string& source, bool same_currency);

// Применяет правила к незаписанным строкам без ручного выбора: первое
// применимое в порядке type, ref, pattern. Кошелёк и игнор по правилу каждый
// раз пересчитываются, категория (with_categories) только ставится.
void apply_rules(std::vector<RowRec>& rows, const std::vector<StatementRule>& rules, const RuleTargets& targets,
                 bool with_categories);

// Ключ (вид, значение) правила, которому учит выбор пользователя; значение
// пусто — учиться не на чем.
std::pair<std::string, std::string> transfer_key(const RowRec& r);
std::pair<std::string, std::string> ignore_key(const RowRec& r);

} // namespace stmt
