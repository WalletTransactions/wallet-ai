#include "imports.hpp"

#include <algorithm>
#include <cstdio>

#include "expense/resolver.hpp"
#include "statement/chunk.hpp"
#include "statement/pattern.hpp"
#include "statement/source.hpp"
#include "statement/textutil.hpp"
#include "statement/verify.hpp"
#include "util/log.hpp"
#include "util/metrics.hpp"
#include "util/uuid.hpp"

using nlohmann::json;

namespace imports {

namespace {

constexpr stmt::Epoch kDay = 86400;

Reply error(int status, const std::string& code) { return {status, {{"error", code}}}; }

std::string iso_date(stmt::Epoch t) {
    long z = static_cast<long>(t / kDay) + 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    long doe = z - era * 146097;
    long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    long mp = (5 * doy + 2) / 153;
    int d = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    int m = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    int y = static_cast<int>(yoe + era * 400 + (m <= 2 ? 1 : 0));
    return stmt::to_iso(y, m, d);
}

std::string iso_time(stmt::Epoch t) {
    char buf[16];
    stmt::Epoch s = ((t % kDay) + kDay) % kDay;
    std::snprintf(buf, sizeof(buf), "T%02lld:%02lld:%02lldZ", s / 3600, (s / 60) % 60, s % 60);
    return iso_date(t) + buf;
}

stmt::Epoch epoch_of(const std::string& iso) {
    stmt::Date d;
    if (!stmt::parse_iso(iso, d)) return 0;
    return static_cast<stmt::Epoch>(stmt::days_from_civil(d.y, d.m, d.d)) * kDay;
}

bool active_status(const std::string& s) { return s == "queued" || s == "extracting" || s == "classifying"; }

std::string wallet_currency(const json& accounts, const std::string& wallet_uuid) {
    for (const auto& w : resolver::parse_accounts(accounts).wallets) {
        if (w.uuid == wallet_uuid) return w.iso_code;
    }
    return {};
}

bool known_category(const json& accounts, const std::string& uuid) {
    for (const auto& c : resolver::parse_accounts(accounts).categories) {
        if (c.uuid == uuid) return true;
    }
    return false;
}

// Строка закрыта: записана или её не пишут (пропущена, дубль, доход, игнор,
// перевод без кошелька).
bool closed(const stmt::RowRec& r) {
    if (r.committed) return true;
    if (r.decision == "skip" || r.decision == "duplicate") return true;
    std::string g = group_of(r);
    return g == "exists" || g == "imported" || g == "income" || g == "transfer" || g == "ignored";
}

std::string trim_comment(const std::string& s) { return stmt::utf8_prefix(stmt::trim(s), 255); }

void count_import(const std::string& status) {
    metrics::inc_counter("ai_statement_imports_total", "Импорты выписок по итоговому статусу.", "status", status);
}

} // namespace

std::string transfer_reason(const stmt::RowRec& r) {
    if (r.counter_wallet_uuid.empty()) return "no_wallet";
    if (r.flow.empty()) return "no_flow";
    return r.same_currency ? "" : "currency_differs";
}

stmt::RuleTargets rule_targets(const stmt::ImportRec& imp) {
    std::set<std::string> archived;
    if (auto it = imp.accounts.find("accounts"); it != imp.accounts.end() && it->is_array()) {
        for (const auto& a : *it) {
            auto flag = a.find("is_archived");
            if (flag != a.end() && *flag == true) archived.insert(a.value("uuid", ""));
        }
    }
    stmt::RuleTargets out;
    auto accounts = resolver::parse_accounts(imp.accounts);
    for (const auto& c : accounts.categories) {
        if (archived.count(c.uuid) == 0) out.categories.insert(c.uuid);
    }
    for (const auto& w : accounts.wallets) {
        if (archived.count(w.uuid) == 0) out.wallets[w.uuid] = w.iso_code;
    }
    out.import_wallet = imp.wallet_uuid;
    out.import_currency = wallet_currency(imp.accounts, imp.wallet_uuid);
    return out;
}

std::string group_of(const stmt::RowRec& r) {
    if (r.decision == "ignore" || (r.rule_ignore == "on" && r.decision.empty())) return "ignored";
    if (r.dir == "income") return "income";
    if (r.dir == "transfer" && !transfer_reason(r).empty()) return "transfer";
    if (!r.check.empty()) return "check";
    if (r.decision == "duplicate") return "exists";
    if (r.decision != "include") {
        if (r.match == "imported") return "imported";
        if (r.match == "exists") return "exists";
        if (r.match == "possible_duplicate") return "possible_duplicate";
    }
    if (r.dir == "expense" && r.category_uuid.empty()) return "needs_category";
    return "ready";
}

void assign_fingerprints(std::vector<stmt::RowRec>& rows, const std::string& wallet_uuid) {
    std::map<std::string, int> seen;
    for (auto& r : rows) {
        // Не r.pattern: отпечаток обязан совпасть с записанными до смены нормализации.
        std::string legacy = stmt::legacy_pattern(r.description);
        std::string key = r.date + "|" + r.amount + "|" + r.dir + "|" + legacy;
        int k = seen[key]++;
        if (r.committed) continue; // записанная строка держит свой uuid
        r.fingerprint = stmt::fingerprint(wallet_uuid, r.date, r.amount, r.dir, legacy, k);
        r.op_uuid = stmt::op_uuid(r.fingerprint);
    }
}

// Кандидат в match_candidates: uuid и дата; категория — только если она есть
// (у kind=expense в отчёте она обычно заполнена).
static json candidate_json(const WalletOp& op) {
    json c = {{"uuid", op.uuid}, {"date", op.date}};
    if (!op.category_name.empty()) c["category_name"] = op.category_name;
    return c;
}

void reconcile(std::vector<stmt::RowRec>& rows, const std::vector<WalletOp>& ops,
               const std::set<std::string>& imported_fps, const std::string& wallet_uuid) {
    std::set<std::string> own; // операции, записанные из этого импорта
    for (const auto& r : rows) {
        if (r.committed) own.insert(r.op_uuid);
    }
    std::vector<bool> used(ops.size(), false);
    for (std::size_t i = 0; i < ops.size(); ++i) used[i] = own.count(ops[i].uuid) != 0;

    std::vector<stmt::RowRec*> order;
    for (auto& r : rows) {
        if (r.committed) continue;
        r.match.clear();
        r.match_candidates = json();
        if (imported_fps.count(r.fingerprint) != 0) {
            r.match = "imported";
            continue;
        }
        if (r.dir == "expense" || (r.dir == "transfer" && transfer_reason(r).empty())) order.push_back(&r);
    }
    std::stable_sort(order.begin(), order.end(), [](const stmt::RowRec* a, const stmt::RowRec* b) {
        return a->date < b->date;
    });
    for (auto* r : order) {
        auto cents = stmt::parse_amount(r->amount);
        if (!cents || r->date.empty()) continue;
        stmt::Epoch day = epoch_of(r->date);
        std::string from;
        std::string to;
        if (r->dir == "transfer") {
            from = r->flow == "out" ? wallet_uuid : r->counter_wallet_uuid;
            to = r->flow == "out" ? r->counter_wallet_uuid : wallet_uuid;
        }
        std::vector<std::size_t> cand;
        for (std::size_t i = 0; i < ops.size(); ++i) {
            if (used[i] || ops[i].cents != *cents || ops[i].from != from || ops[i].to != to) continue;
            stmt::Epoch diff = epoch_of(ops[i].date) - day;
            if (diff >= -kDay && diff <= kDay) cand.push_back(i);
        }
        if (cand.size() == 1) {
            r->match = "exists";
            r->match_candidates = json::array({candidate_json(ops[cand[0]])});
            used[cand[0]] = true;
        } else if (cand.size() > 1) {
            r->match = "possible_duplicate";
            r->match_candidates = json::array();
            for (auto i : cand) r->match_candidates.push_back(candidate_json(ops[i]));
        }
    }
}

Service::Service(stmt::Repo& repo, reports::ReportsApi& reports, std::vector<stmt::Profile> profiles, Config cfg,
                 NowFn now)
    : repo_(repo), reports_(reports), profiles_(std::move(profiles)), cfg_(cfg), now_(std::move(now)) {}

Reply Service::create(const User& u, const json& body) {
    if (!body.is_object()) return error(400, "bad_request");
    bool has_text = body.contains("text") && !body["text"].is_null();
    bool has_file = body.contains("file") && !body["file"].is_null();
    if (has_text && has_file) return error(400, "one_source");
    if (!has_text && !has_file) return error(400, "empty");
    std::string wallet_uuid = body.value("wallet_uuid", std::string{});

    // Профиль: auto (по умолчанию), none, id встроенного или своего формата.
    std::string profile = body.contains("profile") && body["profile"].is_string() ? body["profile"].get<std::string>()
                                                                                    : "auto";
    if (profile != "auto" && profile != "none" && stmt::find_profile(profiles_, profile) == nullptr &&
        !repo_.user_profile(profile, u.user_id)) {
        return error(400, "unknown_profile");
    }

    // Один импорт в работе на пользователя, AI_IMPORTS_MAX_ACTIVE всего.
    auto active = repo_.active_imports();
    for (const auto& imp : active) {
        if (imp.user_id == u.user_id) return {429, {{"error", "import_in_progress"}, {"import_id", imp.id}}};
    }
    if (static_cast<int>(active.size()) >= cfg_.max_active) return error(429, "busy");

    // Кошелёк — из справочника пользователя на этот момент (его токеном).
    auto accounts = reports_.get("/api/reports/accounts", u.token);
    if (accounts.status == 401 || accounts.status == 403) return error(401, "wallet-report не принял токен");
    if (accounts.status != 200) return error(502, "wallet-report недоступен");
    std::string currency = wallet_currency(accounts.body, wallet_uuid);
    if (wallet_uuid.empty() || currency.empty()) return error(400, "unknown_wallet");

    stmt::ImportRec imp;
    imp.id = uuidgen::v4();
    imp.user_id = u.user_id;
    imp.wallet_uuid = wallet_uuid;
    imp.accounts = accounts.body;
    imp.created_at = now_();
    imp.expires_at = imp.created_at + cfg_.ttl_days * kDay;
    imp.status = "queued";

    std::string text;
    bool csv = false;
    if (has_text) {
        if (!body["text"].is_string()) return error(400, "empty");
        text = body["text"].get<std::string>();
        imp.source_name = body.value("source_name", std::string{});
    } else {
        const json& file = body["file"];
        if (!file.is_object() || !file.contains("name") || !file["name"].is_string() ||
            !file.contains("content_base64") || !file["content_base64"].is_string()) {
            return error(400, "unsupported_file");
        }
        imp.source_name = stmt::utf8_prefix(file["name"].get<std::string>(), 200);
        auto src = stmt::extract_file(imp.source_name, file["content_base64"].get<std::string>(), cfg_.file_max_bytes);
        if (src.error == "unsupported_file" || src.error == "bad_base64") return error(400, src.error);
        if (src.error == "too_large") return error(413, "too_large");
        if (src.error == "no_text" || src.error == "pdf_failed") {
            // Скан или битый PDF: импорт сразу failed, чтобы клиент показал причину.
            if (src.error == "pdf_failed") {
                applog::warn("pdftotext failed", {{"event", "pdf_failed"}, {"import_id", imp.id}});
            }
            imp.status = "failed";
            imp.failure = "no_text";
            repo_.create_import(imp, {});
            count_import("failed");
            return {202, {{"import_id", imp.id}, {"status", imp.status}, {"failure", imp.failure}}};
        }
        text = src.text;
        csv = src.csv;
    }

    if (stmt::trim(stmt::normalize_spaces(text)).empty()) return error(400, "empty");
    if (stmt::utf8_length(text) > cfg_.max_chars) return error(413, "too_large");
    imp.source_text = text;
    auto lines = stmt::split_lines(text);

    auto period = stmt::find_period(lines);
    imp.period_from = period.from;
    imp.period_to = period.to;
    imp.format_fingerprint = stmt::format_fingerprint(lines, csv);

    // Профиль: ручной выбор или автоопределение (statement-profiles).
    if (profile == "none") {
        imp.profile_source = "manual";
    } else if (profile != "auto") {
        imp.profile_id = profile;
        imp.profile_source = "manual";
    } else {
        auto builtin = stmt::matching_profiles(profiles_, lines);
        std::optional<stmt::UserProfileRec> own;
        if (!imp.format_fingerprint.empty()) own = repo_.profile_by_fingerprint(u.user_id, imp.format_fingerprint);
        if (builtin.size() == 1) {
            imp.profile_id = builtin[0];
        } else if (builtin.empty() && own) {
            imp.profile_id = own->id;
        } else {
            imp.profile_detect = builtin.empty() ? "none" : "ambiguous";
        }
        if (!imp.profile_id.empty()) imp.profile_source = "auto";
    }
    const stmt::Profile* builtin = stmt::find_profile(profiles_, imp.profile_id);
    if (builtin != nullptr) imp.profile_version = builtin->version;
    // Обрывки водяного знака — пустые строки: номера те же, храним уже чистый текст.
    if (builtin != nullptr && builtin->clean.max_chars > 0) {
        stmt::clean_lines(lines, builtin->clean);
        imp.source_text.clear();
        for (const auto& l : lines) imp.source_text += l + "\n";
    }

    // CSV известного формата — по колонкам профиля, без заданий LLM (D11):
    // строки сразу в базу, планировщик переходит к категориям.
    std::optional<std::vector<stmt::ColumnRow>> by_columns;
    if (csv && builtin != nullptr) by_columns = stmt::parse_by_columns(*builtin, lines);

    // Ни одной строки с суммой (или ни одной строки по колонкам) — не выписка
    // или нечитаемая кодировка: сразу failed, а не пустой ready. Текст не храним.
    if (by_columns ? by_columns->empty()
                   : stmt::money_lines(lines, 1, static_cast<int>(lines.size())) == 0) {
        imp.status = "failed";
        imp.failure = "no_operations";
        imp.source_text.clear();
        repo_.create_import(imp, {});
        count_import("failed");
        applog::info("import has no operations", {{"event", "import_no_operations"}, {"import_id", imp.id}});
        return {202, {{"import_id", imp.id}, {"status", imp.status}, {"failure", imp.failure}}};
    }
    if (by_columns) {
        imp.status = "extracting";
        imp.progress_total = 0;
        repo_.create_import(imp, {});
        stmt::VerifyContext ctx;
        ctx.lines = &lines;
        ctx.chunk_first = 1;
        ctx.chunk_last = static_cast<int>(lines.size());
        ctx.today = iso_date(imp.created_at);
        ctx.period = period;
        ctx.wallet_currency = currency;
        ctx.rules = builtin->check;
        int n = 0;
        for (const auto& cr : *by_columns) {
            auto v = stmt::verify_row(cr.candidate, ctx);
            if (!v) continue;
            stmt::RowRec r;
            r.id = uuidgen::v4();
            r.n = ++n;
            r.lines = v->lines;
            r.date = v->date;
            r.amount = v->amount;
            r.dir = v->dir;
            r.currency = v->currency;
            r.description = v->description;
            r.pattern = stmt::pattern_of(v->description);
            r.check = v->check;
            r.classified = r.dir != "expense";
            r.flow = cr.flow;
            r.source_type = cr.type;
            r.ref = stmt::ref_of({v->description}); // в других колонках — остаток и id операций
            // Окончательные отпечатки — в finish_extraction, как у строк модели.
            r.fingerprint = stmt::fingerprint(imp.wallet_uuid, r.date, r.amount, r.dir, r.pattern, 0);
            r.op_uuid = stmt::op_uuid(r.fingerprint);
            repo_.insert_row(imp.id, r);
        }
        applog::info("import created", {{"event", "import_created"},
                                        {"import_id", imp.id},
                                        {"chunks", 0},
                                        {"lines", lines.size()},
                                        {"by_columns", true},
                                        {"profile", imp.profile_id},
                                        {"profile_detect", imp.profile_detect}});
        if (on_change) on_change();
        return {202, {{"import_id", imp.id}, {"status", imp.status}}};
    }

    // Профиль съедает часть контекста — фрагмент меньше на тот же бюджет.
    std::size_t profile_tokens = stmt::estimate_tokens(profile_prompt_for(imp));
    std::size_t chunk_chars =
        llm::extract_chunk_chars(cfg_.chunk_chars, cfg_.min_chunk_chars, cfg_.llm_context, profile_tokens);
    auto plans = stmt::plan_chunks(lines, chunk_chars);
    if (static_cast<int>(plans.size()) > cfg_.max_chunks) return error(413, "too_large");

    std::vector<stmt::ChunkRec> chunks;
    for (std::size_t i = 0; i < plans.size(); ++i) {
        stmt::ChunkRec c;
        c.n = static_cast<int>(i) + 1;
        c.first_line = plans[i].first_line;
        c.last_line = plans[i].last_line;
        c.date_context = plans[i].date_context;
        chunks.push_back(c);
    }
    imp.progress_total = static_cast<int>(chunks.size());
    repo_.create_import(imp, chunks);
    applog::info("import created", {{"event", "import_created"},
                                    {"import_id", imp.id},
                                    {"chunks", chunks.size()},
                                    {"lines", lines.size()},
                                    {"profile", imp.profile_id},
                                    {"profile_detect", imp.profile_detect}});
    if (on_change) on_change();
    return {202, {{"import_id", imp.id}, {"status", imp.status}}};
}

Reply Service::list(const User& u) {
    json items = json::array();
    for (const auto& imp : repo_.list_imports(u.user_id)) {
        json item = view(imp, nullptr, false);
        if (imp.status == "ready" || imp.status == "done") {
            // Для строки списка «готово: 47 операций» / «записано 31» — без
            // сверки (её делает только GET /imports/{id}).
            int ready = 0;
            int committed = 0;
            auto rows = repo_.rows(imp.id);
            for (const auto& r : rows) {
                if (r.committed) ++committed;
                else if (group_of(r) == "ready" && r.decision != "skip") ++ready;
            }
            item["counts"] = {{"rows", rows.size()}, {"ready", ready}, {"committed", committed}};
        }
        items.push_back(std::move(item));
    }
    return {200, {{"imports", items}}};
}

Reply Service::get(const User& u, const std::string& id, bool force_reconcile) {
    auto imp = repo_.get_import(id, u.user_id);
    if (!imp) return error(404, "импорта нет или он истёк");
    if (imp->status != "ready" && imp->status != "done") return {200, view(*imp, nullptr, false)};

    auto rows = repo_.rows(imp->id);
    bool reconciled = true;
    stmt::Epoch t = now_();
    bool stale = !imp->reconciled_at || t - *imp->reconciled_at >= cfg_.reconcile_cache_secs;
    if (imp->status == "ready" && (stale || force_reconcile)) {
        std::vector<WalletOp> ops;
        if (fetch_ops(u, *imp, rows, ops)) {
            std::vector<std::string> fps;
            for (const auto& r : rows) fps.push_back(r.fingerprint);
            reconcile(rows, ops, repo_.imported(u.user_id, fps), imp->wallet_uuid);
            repo_.save_rows(imp->id, rows);
            imp->reconciled_at = t;
            repo_.save_import(*imp);
        } else {
            reconciled = false;
        }
    }
    return {200, view(*imp, &rows, reconciled)};
}

bool Service::fetch_ops(const User& u, const stmt::ImportRec& imp, const std::vector<stmt::RowRec>& rows,
                        std::vector<WalletOp>& out) {
    std::string from = imp.period_from;
    std::string to = imp.period_to;
    for (const auto& r : rows) {
        if (r.date.empty()) continue;
        if (from.empty() || r.date < from) from = r.date;
        if (to.empty() || r.date > to) to = r.date;
    }
    if (from.empty()) return true; // нечего сверять
    std::string eq = wallet_currency(imp.accounts, imp.wallet_uuid);
    std::string q = "/api/reports/operations?from=" + reports::url_encode(iso_date(epoch_of(from) - 2 * kDay) + " 00:00:00") +
                    "&to=" + reports::url_encode(iso_date(epoch_of(to) + 2 * kDay) + " 23:59:59") +
                    "&eq_currency=" + reports::url_encode(eq) + "&limit=1000";
    std::string cursor;
    for (int page = 0; page < 50; ++page) {
        auto res = reports_.get(q + cursor, u.token);
        if (res.status != 200 || !res.body.contains("operations")) {
            applog::warn("reconcile failed", {{"event", "reconcile_failed"}, {"import_id", imp.id},
                                              {"status", res.status}});
            return false;
        }
        for (const auto& op : res.body["operations"]) {
            bool transfer = op.value("kind", "") == "transfer";
            std::string op_from = transfer ? op.value("from_uuid", "") : "";
            std::string op_to = transfer ? op.value("to_uuid", "") : "";
            bool ours = transfer ? op_from == imp.wallet_uuid || op_to == imp.wallet_uuid
                                 : op.value("kind", "") == "expense" && op.value("wallet_uuid", "") == imp.wallet_uuid;
            if (!ours) continue;
            auto cents = stmt::parse_amount(op.value("amount", ""));
            std::string date = op.value("date", "").substr(0, 10);
            if (!cents) continue;
            out.push_back({op.value("operation_uuid", ""), date, *cents, op.value("category_name", ""), op_from, op_to});
        }
        if (!res.body.value("has_more", false)) return true;
        cursor = "&cursor_date=" + reports::url_encode(res.body.value("next_cursor_date", "")) +
                 "&cursor_uuid=" + reports::url_encode(res.body.value("next_cursor_uuid", ""));
    }
    return true;
}

json Service::profile_json(const stmt::ImportRec& imp) {
    if (imp.profile_id.empty()) return nullptr;
    std::string name;
    if (const auto* p = stmt::find_profile(profiles_, imp.profile_id)) {
        name = p->name;
    } else if (auto own = repo_.user_profile(imp.profile_id, imp.user_id)) {
        name = own->name;
    } else {
        return nullptr; // свой формат удалили
    }
    return {{"id", imp.profile_id}, {"name", name}, {"source", imp.profile_source}};
}

json Service::view(const stmt::ImportRec& imp, const std::vector<stmt::RowRec>* rows, bool reconciled) {
    json j = {{"import_id", imp.id},
              {"status", imp.status},
              {"failure", imp.failure.empty() ? json(nullptr) : json(imp.failure)},
              {"wallet_uuid", imp.wallet_uuid},
              {"source_name", imp.source_name},
              {"created_at", iso_time(imp.created_at)},
              {"expires_at", iso_time(imp.expires_at)},
              {"period", imp.period_from.empty() ? json(nullptr)
                                                 : json{{"from", imp.period_from}, {"to", imp.period_to}}},
              {"profile", profile_json(imp)},
              {"profile_detect", imp.profile_detect.empty() ? json(nullptr) : json(imp.profile_detect)}};
    if (imp.status == "extracting" || imp.status == "classifying") {
        j["progress"] = {{"done", imp.progress_done}, {"total", imp.progress_total}};
    }
    if (imp.paused_since) j["paused_since"] = iso_time(*imp.paused_since);
    if (rows == nullptr) return j;

    auto lines = stmt::split_lines(imp.source_text);
    auto source = [&](const std::vector<int>& ns) {
        json out = json::array();
        for (int n : ns) {
            if (n >= 1 && n <= static_cast<int>(lines.size())) out.push_back({{"n", n}, {"text", lines[n - 1]}});
        }
        return out;
    };
    std::map<std::string, int> groups = {{"ready", 0},     {"needs_category", 0}, {"possible_duplicate", 0},
                                         {"check", 0},     {"exists", 0},         {"imported", 0},
                                         {"income", 0},    {"transfer", 0},       {"ignored", 0},
                                         {"unparsed", 0}};
    json items = json::array();
    json operations = json::array();
    std::set<int> covered;
    auto or_null = [](const std::string& s) { return s.empty() ? json(nullptr) : json(s); };
    for (const auto& r : *rows) {
        std::string g = group_of(r);
        ++groups[g];
        bool transfer = r.dir == "transfer";
        bool by_rule = g == "ignored" && r.decision != "ignore";
        if (r.check.empty()) covered.insert(r.lines.begin(), r.lines.end());
        items.push_back({{"row_id", r.id},
                         {"group", g},
                         {"lines", source(r.lines)},
                         {"date", r.date},
                         {"amount", r.amount},
                         {"dir", r.dir},
                         {"currency", r.currency},
                         {"description", r.description},
                         {"pattern", r.pattern},
                         {"comment", r.comment ? json(*r.comment) : json(nullptr)},
                         {"category_uuid", r.category_uuid.empty() ? json(nullptr) : json(r.category_uuid)},
                         {"source", by_rule                     ? json("rule")
                                    : r.origin == "manual"      ? json("manual")
                                    : r.category_source.empty() ? json(nullptr)
                                                                : json(r.category_source)},
                         {"suggestion", r.suggestion.empty() ? json(nullptr) : json(r.suggestion)},
                         {"check", r.check.empty() ? json(nullptr) : json(r.check)},
                         {"match", r.match.empty() ? json(nullptr) : json(r.match)},
                         {"match_candidates", r.match_candidates},
                         {"decision", r.decision.empty() ? json(nullptr) : json(r.decision)},
                         {"flow", transfer ? or_null(r.flow) : json(nullptr)},
                         {"counter_wallet_uuid", transfer ? or_null(r.counter_wallet_uuid) : json(nullptr)},
                         {"counter_source",
                          transfer && !r.counter_wallet_uuid.empty() ? or_null(r.counter_source) : json(nullptr)},
                         {"transfer_reason", transfer ? or_null(transfer_reason(r)) : json(nullptr)},
                         {"edited", r.edited},
                         {"committed", r.committed}});
        if (g == "ready" && r.decision != "skip" && !r.committed) {
            const std::string& other = transfer ? r.counter_wallet_uuid : r.category_uuid;
            bool incoming = transfer && r.flow == "in";
            operations.push_back({{"uuid", r.op_uuid},
                                  {"row_id", r.id},
                                  {"date", r.date + " 12:00:00"},
                                  {"acc_fr_uuid", incoming ? other : imp.wallet_uuid},
                                  {"acc_to_uuid", incoming ? imp.wallet_uuid : other},
                                  {"amount", r.amount},
                                  {"comment", trim_comment(r.comment ? *r.comment : r.description)}});
        }
    }
    json unparsed = json::array();
    auto rules = check_rules_for(imp);
    for (int n : stmt::uncovered_lines(lines, 1, static_cast<int>(lines.size()), covered, rules.stop_words)) {
        unparsed.push_back({{"n", n}, {"text", lines[n - 1]}});
    }
    groups["unparsed"] = static_cast<int>(unparsed.size());
    j["groups"] = groups;
    j["rows"] = items;
    j["unparsed"] = unparsed;
    j["operations"] = operations;
    j["reconciled"] = reconciled;
    return j;
}

Reply Service::remove(const User& u, const std::string& id) {
    auto imp = repo_.get_import(id, u.user_id);
    if (!imp) return error(404, "импорта нет или он истёк");
    if (on_delete) on_delete(imp->id);
    repo_.delete_import(imp->id);
    if (active_status(imp->status)) count_import("cancelled");
    applog::info("import deleted", {{"event", "import_deleted"}, {"import_id", imp->id}, {"status", imp->status}});
    return {204, nullptr};
}

void Service::forget_user(const std::string& user_id) {
    if (on_delete) {
        for (const auto& imp : repo_.active_imports()) {
            if (imp.user_id == user_id) on_delete(imp.id);
        }
    }
    repo_.delete_user(user_id);
}

Reply Service::retry(const User& u, const std::string& id) {
    auto imp = repo_.get_import(id, u.user_id);
    if (!imp) return error(404, "импорта нет или он истёк");
    if (imp->status != "failed" || imp->failure == "no_text" || imp->failure == "no_operations") {
        return error(409, "not_retryable");
    }
    for (const auto& other : repo_.active_imports()) {
        if (other.user_id == u.user_id) return {429, {{"error", "import_in_progress"}, {"import_id", other.id}}};
    }
    for (auto c : repo_.chunks(imp->id)) {
        if (c.status == "pending" && c.attempts > 0) {
            c.attempts = 0;
            repo_.save_chunk(imp->id, c);
        }
    }
    imp->status = "extracting"; // планировщик сам перейдёт дальше, если фрагменты разобраны
    imp->failure.clear();
    imp->paused_since.reset();
    repo_.save_import(*imp);
    if (on_change) on_change();
    return {202, {{"import_id", imp->id}, {"status", imp->status}}};
}

void Service::learn_format(const User& u, const stmt::ImportRec& imp, const stmt::RowRec& row) {
    if (imp.format_fingerprint.empty()) return;
    auto lines = stmt::split_lines(imp.source_text);
    std::string source;
    for (int n : row.lines) {
        if (n >= 1 && n <= static_cast<int>(lines.size())) source += lines[n - 1] + "\n";
    }
    if (source.empty()) return;
    auto profile = repo_.profile_by_fingerprint(u.user_id, imp.format_fingerprint);
    if (!profile) {
        std::string name = imp.source_name.empty() ? "Мой формат" : imp.source_name;
        profile = repo_.create_profile(u.user_id, imp.format_fingerprint, name);
    }
    json expected = {{"date", row.date}, {"amount", row.amount}, {"dir", row.dir}, {"description", row.description}};
    if (!row.currency.empty()) expected["currency"] = row.currency;
    repo_.add_example(profile->id, {source, expected}, cfg_.examples_per_format);
}

void Service::maybe_done(stmt::ImportRec& imp, const std::vector<stmt::RowRec>& rows, bool written) {
    if (imp.status != "ready") return;
    for (const auto& r : rows) {
        // Правка другой строки не должна отнять возможность выбрать кошелёк.
        if (!written && !r.committed && r.decision.empty() && group_of(r) == "transfer" &&
            transfer_reason(r) != "currency_differs") {
            return;
        }
        if (!closed(r)) return;
    }
    imp.status = "done";
    imp.done_at = now_();
    imp.expires_at = std::min(*imp.done_at + cfg_.done_ttl_days * kDay, imp.created_at + cfg_.ttl_days * kDay);
    count_import("done");
}

Reply Service::patch_rows(const User& u, const std::string& id, const json& body) {
    auto imp = repo_.get_import(id, u.user_id);
    if (!imp) return error(404, "импорта нет или он истёк");
    if (imp->status != "ready") return error(409, "not_ready");
    if (!body.is_object() || !body.contains("rows") || !body["rows"].is_array()) return error(400, "bad_request");
    auto rows = repo_.rows(imp->id);
    std::string today = iso_date(now_());
    const std::string currency = wallet_currency(imp->accounts, imp->wallet_uuid);

    // Сначала проверка всей пачки — правки применяются все или ни одной.
    for (const auto& p : body["rows"]) {
        if (!p.is_object() || !p.contains("row_id") || !p["row_id"].is_string()) return error(400, "bad_request");
        auto it = std::find_if(rows.begin(), rows.end(), [&](const stmt::RowRec& r) { return r.id == p["row_id"]; });
        if (it == rows.end()) return error(400, "unknown_row");
        if (it->committed) return error(409, "row_committed");
        if (p.contains("category_uuid") && !p["category_uuid"].is_null() &&
            (!p["category_uuid"].is_string() || !known_category(imp->accounts, p["category_uuid"]))) {
            return error(400, "unknown_category");
        }
        if (p.contains("amount")) {
            auto cents = p["amount"].is_string() ? stmt::parse_amount(p["amount"]) : std::nullopt;
            if (!cents || *cents <= 0) return error(400, "bad_amount");
        }
        if (p.contains("date")) {
            stmt::Date d;
            if (!p["date"].is_string() || !stmt::parse_iso(p["date"], d) || p["date"].get<std::string>() > today) {
                return error(400, "bad_date");
            }
        }
        if (p.contains("dir") && (!p["dir"].is_string() || (p["dir"] != "expense" && p["dir"] != "income" &&
                                                             p["dir"] != "transfer"))) {
            return error(400, "bad_dir");
        }
        std::string dir = p.contains("dir") ? p["dir"].get<std::string>() : it->dir;
        if (p.contains("flow") && !p["flow"].is_null()) {
            if (p["flow"] != "in" && p["flow"] != "out") return error(400, "bad_flow");
            if (dir != "transfer") return error(400, "not_transfer");
        }
        if (p.contains("counter_wallet_uuid") && !p["counter_wallet_uuid"].is_null()) {
            const auto& w = p["counter_wallet_uuid"];
            if (dir != "transfer") return error(400, "not_transfer");
            if (!w.is_string() || wallet_currency(imp->accounts, w).empty()) return error(400, "unknown_wallet");
            if (w == imp->wallet_uuid) return error(400, "same_wallet");
        }
        if (p.contains("decision") && !p["decision"].is_null() &&
            (!p["decision"].is_string() || (p["decision"] != "include" && p["decision"] != "skip" &&
                                            p["decision"] != "duplicate" && p["decision"] != "ignore"))) {
            return error(400, "bad_decision");
        }
        if (p.contains("comment") && !p["comment"].is_null() && !p["comment"].is_string()) {
            return error(400, "bad_comment");
        }
    }

    for (const auto& p : body["rows"]) {
        auto& row = *std::find_if(rows.begin(), rows.end(), [&](const stmt::RowRec& r) { return r.id == p["row_id"]; });
        bool format_edit = false;
        if (p.contains("amount")) {
            std::string amount = stmt::format_cents(*stmt::parse_amount(p["amount"]));
            format_edit = format_edit || amount != row.amount;
            row.amount = amount;
            if (row.check == "amount_not_in_text" || row.check == "currency_mismatch") row.check.clear();
            row.currency.clear(); // сумма теперь в валюте кошелька
            row.edited = true;
        }
        if (p.contains("date")) {
            format_edit = format_edit || p["date"] != row.date;
            row.date = p["date"];
            if (row.check == "date_not_in_text") row.check.clear();
            row.edited = true;
        }
        if (p.contains("dir")) {
            std::string dir = p["dir"];
            format_edit = format_edit || dir != row.dir;
            if (dir == "transfer" && row.dir != dir && row.flow.empty()) row.flow = row.dir == "income" ? "in" : "out";
            if (dir != row.dir) stmt::set_counter(row, "", "", false);
            row.dir = dir;
            row.edited = true;
        }
        if (p.contains("comment")) row.comment = p["comment"].is_null() ? std::nullopt
                                                                        : std::optional<std::string>(trim_comment(p["comment"]));
        if (p.contains("flow")) {
            std::string flow = p["flow"].is_null() ? "" : p["flow"].get<std::string>();
            if (flow != row.flow && row.match != "imported") {
                row.match.clear();
                row.match_candidates = json();
            }
            row.flow = flow;
        }
        if (p.contains("counter_wallet_uuid") && row.dir == "transfer") {
            const auto& w = p["counter_wallet_uuid"];
            std::string wallet = w.is_null() ? "" : w.get<std::string>();
            // manual без кошелька — выбор снят: правило его не вернёт.
            stmt::set_counter(row, wallet, "manual",
                              !wallet.empty() && wallet_currency(imp->accounts, wallet) == currency);
            auto [kind, key] = stmt::transfer_key(row);
            if (!wallet.empty() && !key.empty()) repo_.upsert_rule(u.user_id, kind, key, "transfer", wallet);
        }
        if (p.contains("decision")) {
            std::string decision = p["decision"].is_null() ? "" : p["decision"].get<std::string>();
            // Вернуть строку из игнора — не то же, что «писать, даже если дубль».
            if (group_of(row) == "ignored" && (decision.empty() || decision == "include")) {
                decision.clear();
                row.rule_ignore = "off";
            }
            row.decision = decision;
            if (decision == "ignore") {
                row.rule_ignore.clear();
                auto [kind, key] = stmt::ignore_key(row);
                if (!key.empty()) repo_.upsert_rule(u.user_id, kind, key, "ignore", "");
            }
        }
        for (const char* field : {"amount", "date", "dir", "flow", "counter_wallet_uuid", "decision"}) {
            if (p.contains(field)) imp->reconciled_at.reset(); // новая сверка при следующем GET
        }
        if (p.contains("category_uuid")) {
            row.category_uuid = p["category_uuid"].is_null() ? "" : p["category_uuid"].get<std::string>();
            row.category_source = row.category_uuid.empty() ? "" : "user";
            // Правило продавца и соседние строки с тем же pattern (statement-categorization).
            if (!row.category_uuid.empty() && !row.pattern.empty() && row.dir == "expense") {
                // Строка импорта, созданного до обновления, держит прежний pattern.
                repo_.upsert_rule(u.user_id, "pattern", stmt::rule_pattern(row.pattern), "category", row.category_uuid);
                for (auto& other : rows) {
                    if (&other == &row || other.committed || other.pattern != row.pattern ||
                        other.category_source == "user") {
                        continue;
                    }
                    other.category_uuid = row.category_uuid;
                    other.category_source = "rule";
                }
            }
        }
        if (format_edit) learn_format(u, *imp, row);
    }
    // Кошельки и игнор — остальным строкам импорта; категории соседям — выше.
    stmt::apply_rules(rows, repo_.rules(u.user_id), rule_targets(*imp), false);
    assign_fingerprints(rows, imp->wallet_uuid);
    repo_.save_rows(imp->id, rows);
    maybe_done(*imp, rows, false);
    repo_.save_import(*imp);
    return {200, view(*imp, &rows, true)};
}

Reply Service::add_row(const User& u, const std::string& id, const json& body) {
    auto imp = repo_.get_import(id, u.user_id);
    if (!imp) return error(404, "импорта нет или он истёк");
    if (imp->status != "ready") return error(409, "not_ready");
    auto lines = stmt::split_lines(imp->source_text);
    if (!body.is_object() || !body.contains("line") || !body["line"].is_number_integer()) {
        return error(400, "bad_line");
    }
    int line = body["line"];
    if (line < 1 || line > static_cast<int>(lines.size())) return error(400, "bad_line");
    auto cents = body.contains("amount") && body["amount"].is_string() ? stmt::parse_amount(body["amount"])
                                                                       : std::nullopt;
    if (!cents || *cents <= 0) return error(400, "bad_amount");
    stmt::Date d;
    std::string date = body.value("date", std::string{});
    if (!stmt::parse_iso(date, d) || date > iso_date(now_())) return error(400, "bad_date");
    std::string category = body.value("category_uuid", std::string{});
    if (!category.empty() && !known_category(imp->accounts, category)) return error(400, "unknown_category");

    auto rows = repo_.rows(imp->id);
    stmt::RowRec r;
    r.id = uuidgen::v4();
    r.n = rows.empty() ? 1 : rows.back().n + 1;
    r.lines = {line};
    r.date = date;
    r.amount = stmt::format_cents(*cents);
    r.dir = "expense";
    r.description = stmt::trim(body.value("description", std::string{}));
    if (r.description.empty()) r.description = stmt::trim(stmt::normalize_spaces(lines[line - 1]));
    r.pattern = stmt::pattern_of(r.description);
    if (body.contains("comment") && body["comment"].is_string()) r.comment = trim_comment(body["comment"]);
    r.category_uuid = category;
    r.category_source = category.empty() ? "" : "user";
    r.classified = true;
    r.origin = "manual";
    r.edited = true;
    rows.push_back(r);
    assign_fingerprints(rows, imp->wallet_uuid);
    repo_.insert_row(imp->id, rows.back());
    if (!category.empty() && !r.pattern.empty()) repo_.upsert_rule(u.user_id, "pattern", r.pattern, "category", category);
    repo_.save_rows(imp->id, rows);
    imp->reconciled_at.reset(); // новая строка проходит ту же сверку при следующем GET
    repo_.save_import(*imp);
    return {201, view(*imp, &rows, true)};
}

Reply Service::committed(const User& u, const std::string& id, const json& body) {
    auto imp = repo_.get_import(id, u.user_id);
    if (!imp) return error(404, "импорта нет или он истёк");
    if (imp->status != "ready") return error(409, "not_ready");
    if (!body.is_object() || !body.contains("row_ids") || !body["row_ids"].is_array()) return error(400, "bad_request");
    auto rows = repo_.rows(imp->id);
    std::vector<std::string> fps;
    for (const auto& rid : body["row_ids"]) {
        auto it = std::find_if(rows.begin(), rows.end(), [&](const stmt::RowRec& r) { return r.id == rid; });
        if (it == rows.end()) return error(400, "unknown_row");
        if (it->committed) continue;
        it->committed = true;
        fps.push_back(it->fingerprint);
    }
    repo_.add_imported(u.user_id, fps);
    repo_.save_rows(imp->id, rows);
    maybe_done(*imp, rows, true);
    repo_.save_import(*imp);
    applog::info("import rows committed", {{"event", "import_committed"},
                                           {"import_id", imp->id},
                                           {"rows", fps.size()},
                                           {"status", imp->status}});
    return {200, view(*imp, &rows, true)};
}

Reply Service::profiles(const User& u) {
    json out = json::array();
    for (const auto& p : profiles_) out.push_back({{"id", p.id}, {"name", p.name}, {"kind", "builtin"}});
    for (const auto& p : repo_.user_profiles(u.user_id)) {
        out.push_back({{"id", p.id}, {"name", p.name}, {"kind", "own"}, {"examples", p.examples}});
    }
    return {200, {{"profiles", out}}};
}

Reply Service::patch_profile(const User& u, const std::string& id, const json& body) {
    if (stmt::find_profile(profiles_, id) != nullptr) return error(403, "builtin_profile");
    if (!body.is_object() || !body.contains("name") || !body["name"].is_string() ||
        stmt::trim(body["name"]).empty()) {
        return error(400, "bad_name");
    }
    if (!repo_.rename_profile(id, u.user_id, stmt::utf8_prefix(stmt::trim(body["name"]), 100))) {
        return error(404, "формата нет");
    }
    auto p = repo_.user_profile(id, u.user_id);
    return {200, {{"id", p->id}, {"name", p->name}, {"kind", "own"}, {"examples", p->examples}}};
}

Reply Service::delete_profile(const User& u, const std::string& id) {
    if (stmt::find_profile(profiles_, id) != nullptr) return error(403, "builtin_profile");
    if (!repo_.delete_profile(id, u.user_id)) return error(404, "формата нет");
    return {204, nullptr};
}

namespace {

constexpr int kRulesPage = 100;
constexpr int kRulesPageMax = 500;
constexpr std::size_t kRulePatternMax = 200; // байт

json rule_json(const stmt::RuleRec& r) {
    return {{"id", r.id},
            {"pattern", r.pattern},
            {"category_uuid", r.category_uuid},
            {"updated_at", iso_time(r.updated_us / 1000000)}};
}

bool digits(const std::string& s, std::size_t max) {
    return !s.empty() && s.size() <= max && s.find_first_not_of("0123456789") == std::string::npos;
}

// «<микросекунды>_<uuid>»; клиент возвращает его как есть.
std::optional<stmt::RuleCursor> parse_cursor(const std::string& s) {
    auto sep = s.find('_');
    if (sep == std::string::npos || !digits(s.substr(0, sep), 17)) return std::nullopt;
    std::string id = s.substr(sep + 1);
    if (id.size() != 36) return std::nullopt;
    for (std::size_t i = 0; i < id.size(); ++i) {
        bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? id[i] != '-' : std::isxdigit(static_cast<unsigned char>(id[i])) == 0) return std::nullopt;
    }
    return stmt::RuleCursor{std::stoll(s.substr(0, sep)), id};
}

} // namespace

Reply Service::merchant_rules(const User& u, const std::string& q, const std::string& limit,
                              const std::string& cursor) {
    int n = kRulesPage;
    if (!limit.empty()) {
        if (!digits(limit, 6) || std::stoi(limit) == 0) return error(400, "bad_limit");
        n = std::min(std::stoi(limit), kRulesPageMax);
    }
    std::optional<stmt::RuleCursor> after;
    if (!cursor.empty() && !(after = parse_cursor(cursor))) return error(400, "bad_cursor");
    // На одно больше страницы — есть ли следующая.
    auto rules = repo_.list_rules(u.user_id, stmt::upper(stmt::trim(q)), n + 1, after);
    json next = nullptr;
    if (static_cast<int>(rules.size()) > n) {
        rules.resize(static_cast<std::size_t>(n));
        next = std::to_string(rules.back().updated_us) + "_" + rules.back().id;
    }
    json out = json::array();
    for (const auto& r : rules) out.push_back(rule_json(r));
    return {200, {{"rules", out}, {"next_cursor", next}}};
}

std::optional<Reply> Service::rule_category(const User& u, const json& body, std::string& out) {
    if (!body.is_object() || !body.contains("category_uuid") || !body["category_uuid"].is_string()) {
        return error(400, "unknown_category");
    }
    auto accounts = reports_.get("/api/reports/accounts", u.token);
    if (accounts.status == 401 || accounts.status == 403) return error(401, "wallet-report не принял токен");
    if (accounts.status != 200) return error(502, "wallet-report недоступен");
    out = body["category_uuid"].get<std::string>();
    if (!known_category(accounts.body, out)) return error(400, "unknown_category");
    return std::nullopt;
}

Reply Service::create_rule(const User& u, const json& body) {
    if (!body.is_object() || !body.contains("pattern") || !body["pattern"].is_string()) {
        return error(400, "bad_pattern");
    }
    std::string pattern = stmt::pattern_of(body["pattern"].get<std::string>());
    if (pattern.empty() || pattern.size() > kRulePatternMax) return error(400, "bad_pattern");
    std::string category;
    if (auto bad = rule_category(u, body, category)) return *bad;
    auto [rule, created] = repo_.put_rule(u.user_id, pattern, category);
    return {created ? 201 : 200, rule_json(rule)};
}

Reply Service::patch_rule(const User& u, const std::string& id, const json& body) {
    std::string category;
    if (auto bad = rule_category(u, body, category)) return *bad;
    auto rule = repo_.set_rule_category(id, u.user_id, category);
    if (!rule) return error(404, "правила нет");
    return {200, rule_json(*rule)};
}

Reply Service::delete_rule(const User& u, const std::string& id) {
    if (!repo_.delete_rule(id, u.user_id)) return error(404, "правила нет");
    return {204, nullptr};
}

Reply Service::statement_rules(const User& u) {
    json out = json::array();
    for (const auto& r : repo_.rules(u.user_id)) {
        json j = {{"id", r.id},
                  {"key_kind", r.key_kind},
                  {"key", r.key},
                  {"action", r.action},
                  {"updated_at", iso_time(r.updated_us / 1000000)}};
        if (r.action == "category") j["category_uuid"] = r.target_uuid;
        if (r.action == "transfer") j["wallet_uuid"] = r.target_uuid;
        out.push_back(std::move(j));
    }
    return {200, {{"rules", out}}};
}

Reply Service::delete_statement_rule(const User& u, const std::string& id) {
    if (!repo_.delete_statement_rule(id, u.user_id)) return error(404, "правила нет");
    return {204, nullptr};
}

std::string Service::profile_prompt_for(const stmt::ImportRec& imp) {
    if (imp.profile_id.empty()) return {};
    const stmt::Profile* builtin = stmt::find_profile(profiles_, imp.profile_id);
    std::optional<stmt::UserProfileRec> own;
    if (builtin == nullptr) {
        own = repo_.user_profile(imp.profile_id, imp.user_id);
    } else if (!imp.format_fingerprint.empty()) {
        // Свой формат поверх встроенного: свои примеры раньше встроенных.
        own = repo_.profile_by_fingerprint(imp.user_id, imp.format_fingerprint);
    }
    std::vector<stmt::Example> examples;
    if (own) {
        for (const auto& e : repo_.examples(own->id)) examples.push_back({e.source_lines, e.expected});
    }
    return stmt::profile_prompt(builtin, examples, cfg_.profile_max_tokens);
}

stmt::CheckRules Service::check_rules_for(const stmt::ImportRec& imp) const {
    if (const auto* p = stmt::find_profile(profiles_, imp.profile_id)) return p->check;
    return {};
}

bool Service::cleans_text(const stmt::ImportRec& imp) const {
    const auto* p = stmt::find_profile(profiles_, imp.profile_id);
    return p != nullptr && p->clean.max_chars > 0;
}

} // namespace imports
