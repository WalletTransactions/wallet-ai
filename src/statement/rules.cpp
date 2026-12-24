#include "statement/rules.hpp"

#include "statement/pattern.hpp"

namespace stmt {

namespace {

bool digit(char c) { return c >= '0' && c <= '9'; }

} // namespace

std::string ref_of(const std::vector<std::string>& texts) {
    std::string best;
    for (const auto& s : texts) {
        for (std::size_t i = 0; i < s.size();) {
            if (!digit(s[i])) {
                ++i;
                continue;
            }
            std::size_t end = i;
            while (end < s.size() && digit(s[end])) ++end;
            // «120000.00» и дробная часть курса «1.158472» — не номера.
            auto point = [&](std::size_t at) { return s[at] == '.' || s[at] == ','; };
            bool fraction = i >= 2 && point(i - 1) && digit(s[i - 2]);
            bool has_fraction = end + 1 < s.size() && point(end) && digit(s[end + 1]);
            if (end - i >= 6 && !fraction && !has_fraction && end - i > best.size()) best = s.substr(i, end - i);
            i = end;
        }
    }
    return best.empty() ? best : best.substr(best.size() - 4);
}

void set_counter(RowRec& r, const std::string& wallet, const std::string& source, bool same_currency) {
    if (r.counter_wallet_uuid != wallet && r.match != "imported") {
        r.match.clear();
        r.match_candidates = nlohmann::json();
    }
    r.counter_wallet_uuid = wallet;
    r.counter_source = source;
    r.same_currency = same_currency;
}

void apply_rules(std::vector<RowRec>& rows, const std::vector<StatementRule>& rules, const RuleTargets& targets,
                 bool with_categories) {
    std::map<std::pair<std::string, std::string>, const StatementRule*> by_key;
    for (const auto& rule : rules) by_key[{rule.key_kind, rule.key}] = &rule;

    for (auto& r : rows) {
        if (r.committed) continue;
        auto applicable = [&](const StatementRule& rule) {
            if (rule.action == "ignore") return r.rule_ignore != "off";
            if (rule.action == "transfer") {
                return r.dir == "transfer" && rule.target_uuid != targets.import_wallet &&
                       targets.wallets.count(rule.target_uuid) != 0;
            }
            return r.dir == "expense" && targets.categories.count(rule.target_uuid) != 0;
        };
        const StatementRule* found = nullptr;
        const std::pair<std::string, std::string> keys[] = {
            {"type", r.source_type}, {"ref", r.ref}, {"pattern", rule_pattern(r.pattern)}};
        for (const auto& key : keys) {
            auto it = key.second.empty() ? by_key.end() : by_key.find(key);
            if (it == by_key.end() || !applicable(*it->second)) continue;
            found = it->second;
            break;
        }
        std::string action = found == nullptr ? "" : found->action;

        if (r.rule_ignore != "off") r.rule_ignore = action == "ignore" ? "on" : "";
        if (r.dir == "transfer" && r.counter_source != "manual") {
            if (action == "transfer") {
                set_counter(r, found->target_uuid, "rule",
                            targets.wallets.at(found->target_uuid) == targets.import_currency);
            } else {
                set_counter(r, "", "", false);
            }
        }
        if (with_categories && action == "category" && r.category_source != "user") {
            r.category_uuid = found->target_uuid;
            r.category_source = "rule";
        }
    }
}

std::pair<std::string, std::string> transfer_key(const RowRec& r) {
    if (!r.ref.empty()) return {"ref", r.ref};
    if (!r.source_type.empty()) return {"type", r.source_type};
    return {"pattern", rule_pattern(r.pattern)};
}

std::pair<std::string, std::string> ignore_key(const RowRec& r) {
    // Тип расхода («Card Payment») — это все покупки сразу.
    if (r.dir != "expense" && !r.source_type.empty()) return {"type", r.source_type};
    return {"pattern", rule_pattern(r.pattern)};
}

} // namespace stmt
