// wallet-ai — единая точка доступа к LLM (org/docs/TODO_wallet_ai.md):
// разбор трат текстом, импорт выписок, чат с инструментами. Клиенты — веб
// (через гейтвей, /api/ai/*) и Telegram-бот (напрямую).
//
// Инвариант: сервис ничего не пишет в кошелёк. Он возвращает черновики и
// читает данные токеном пользователя; запись делает клиент после
// подтверждения. Токены не выпускает — только проверяет по JWKS google-auth.
//
// Каркас, проверка токена (aud wallet-ai, scope ai:use), GET /api/ai/status,
// фоновая проба LLM; задания (/api/ai/jobs) и их воркеры — шаг 3; чат с
// инструментами wallet-mcp и провайдеры — openspec/changes/add-chat-agent.

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include <ctime>

#include "access.hpp"
#include "ai.hpp"
#include "app_state.hpp"
#include "docs.hpp"
#include "httplib.h"
#include "imports_http.hpp"
#include "statement/repo.hpp"
#include "llm_probe.hpp"
#include "nlohmann/json.hpp"
#include "util/dotenv.hpp"
#include "util/jwks.hpp"
#include "util/log.hpp"
#include "util/metrics.hpp"
#include "version.hpp"

namespace {

std::string env_or(const char* key, const std::string& fallback) {
    const char* v = std::getenv(key);
    return (v != nullptr && *v != '\0') ? std::string(v) : fallback;
}

std::string env_required(const char* key, const std::string& hint) {
    const char* v = std::getenv(key);
    if (v == nullptr || *v == '\0') {
        applog::error(std::string(key) + " must be set — " + hint + " (см. README.md)");
        std::exit(1);
    }
    return std::string(v);
}

std::string strip_trailing_slash(std::string url) {
    while (!url.empty() && url.back() == '/') url.pop_back();
    return url;
}

// Тела запросов в лог не пишем вовсе: здесь будут тексты трат и выписок
// (TODO_wallet_ai.md, §9; приватность — §4.3 плана бота).

// trace_id ставит гейтвей (или бот) — сам сервис новый не порождает.
httplib::Server::HandlerResponse handle_pre_routing(const httplib::Request& req, httplib::Response& res) {
    applog::start_request_timer();
    std::string trace_id = req.get_header_value("X-Trace-Id");
    if (!trace_id.empty()) {
        applog::set_trace_id(trace_id);
        res.set_header("X-Trace-Id", trace_id);
    }
    return httplib::Server::HandlerResponse::Unhandled;
}

void set_llm_status(AppState& state, llm::ProbeResult r) {
    llm::ProbeResult prev = state.llm_status.exchange(r);
    metrics::set_gauge("llm_up", "LLM отвечает и нужная модель загружена (1/0).", r == llm::ProbeResult::Ok ? 1 : 0);
    // В лог — только смена состояния, а не каждая проба.
    if (prev == r) return;
    nlohmann::json details = {{"event", "llm_probe"}, {"result", llm::to_string(r)}};
    if (r == llm::ProbeResult::Ok) {
        applog::info("LLM available", details);
    } else if (r == llm::ProbeResult::Unauthorized) {
        applog::error("LLM answered 401/403 — check LLM_API_KEY", details);
    } else if (r != llm::ProbeResult::Disabled) {
        applog::warn("LLM unavailable", details);
    }
}

int env_int(const char* key, int fallback) { return std::stoi(env_or(key, std::to_string(fallback))); }

// Импорт выписок (openspec/changes/add-statement-import). Необязателен: без
// DATABASE_URL или промптов сервис работает, а /api/ai/imports отвечает 503.
// База может подняться позже сервиса — подключение повторяется в фоне;
// указатели в state выставляются до db_up = true, хендлеры смотрят на db_up.
void setup_imports(AppState& state, const std::string& prompt_dir, const std::string& database_url) {
    if (database_url.empty()) {
        applog::warn("DATABASE_URL не задан — импорт выписок выключен", {{"event", "imports_disabled"}});
        return;
    }
    llm::StatementPrompts prompts;
    try {
        prompts.rows = llm::load_prompt(prompt_dir + "/extract_rows.txt");
        prompts.classify = llm::load_prompt(prompt_dir + "/classify_rows.txt");
    } catch (const std::exception& e) {
        applog::error(std::string("импорт выписок выключен: ") + e.what(), {{"event", "imports_disabled"}});
        return;
    }
    // Клиент LLM с промптами импорта заменяет созданный выше (тот же конфиг).
    state.llm_client = llm::make_http_client(state.llm, state.expense_prompt, prompts);
    state.imports_enabled = true;

    imports::Config cfg;
    cfg.chunk_chars = static_cast<std::size_t>(env_int("AI_EXTRACT_CHUNK_CHARS", 1800));
    cfg.llm_context = env_int("LLM_CONTEXT", 8192);
    cfg.max_active = env_int("AI_IMPORTS_MAX_ACTIVE", 3);
    cfg.ttl_days = env_int("AI_IMPORT_TTL_DAYS", 90);
    cfg.done_ttl_days = env_int("AI_IMPORT_DONE_TTL_DAYS", 7);
    cfg.pause_max_mins = env_int("AI_IMPORT_PAUSE_MAX_MINS", 60);
    cfg.classify_min_confidence = std::stod(env_or("AI_CLASSIFY_MIN_CONFIDENCE", "0.7"));
    cfg.profile_max_tokens = static_cast<std::size_t>(env_int("AI_PROFILE_MAX_TOKENS", 500));
    auto profiles = stmt::load_profiles(prompt_dir + "/banks");

    llm::CallOptions extract_opts; // max_tokens — по числу строк фрагмента
    extract_opts.reasoning_effort = "none";
    extract_opts.timeout_ms = env_int("AI_JOB_TIMEOUT_SECS_EXTRACT_ROWS", 180) * 1000;
    llm::CallOptions classify_opts;
    classify_opts.reasoning_effort = "none";
    classify_opts.max_tokens = env_int("LLM_MAX_TOKENS_CLASSIFY_ROWS", 1024);
    classify_opts.timeout_ms = env_int("AI_JOB_TIMEOUT_SECS_CLASSIFY_ROWS", 60) * 1000;

    // Обработчики видов — сразу: воркеры стартуют раньше, чем база.
    state.job_handlers["extract_rows"] = [&state](const jobs::Job& job) {
        return state.db_up.load() ? state.import_runner->handle_extract(job)
                                  : parse_expense::Outcome{jobs::Status::Failed, nullptr, "unavailable", {}};
    };
    state.job_handlers["classify_rows"] = [&state](const jobs::Job& job) {
        return state.db_up.load() ? state.import_runner->handle_classify(job)
                                  : parse_expense::Outcome{jobs::Status::Failed, nullptr, "unavailable", {}};
    };

    std::size_t pool_size = static_cast<std::size_t>(std::max(1, env_int("AI_DB_POOL_SIZE", 4)));
    std::thread([&state, database_url, pool_size, cfg, profiles = std::move(profiles), extract_opts,
                 classify_opts]() mutable {
        // Подключение и проверка схемы — до успеха, раз в 30 с.
        for (;;) {
            try {
                auto pool = std::make_unique<db::Pool>(database_url, pool_size);
                pool->acquire()->verify_schema();
                state.db = std::move(pool);
                break;
            } catch (const std::exception& e) {
                applog::warn("база ai недоступна, импорт выписок ждёт", {{"event", "db_unavailable"},
                                                                         {"error", e.what()}});
                std::this_thread::sleep_for(std::chrono::seconds(30));
            }
        }
        state.repo = stmt::make_pg_repo(*state.db);
        try {
            int changed = state.repo->renormalize_rules();
            if (changed > 0) {
                applog::info("правила продавцов пересчитаны", {{"event", "rules_renormalized"}, {"changed", changed}});
            }
        } catch (const std::exception& e) { // правила старого вида просто не найдутся; повтор — при следующем старте
            applog::warn("правила продавцов не пересчитаны", {{"event", "rules_renormalize_failed"},
                                                               {"error", e.what()}});
        }
        state.settings_repo = providers::make_pg_settings_repo(*state.db);
        state.import_service = std::make_unique<imports::Service>(
            *state.repo, *state.reports, std::move(profiles), cfg,
            [] { return static_cast<stmt::Epoch>(std::time(nullptr)); });
        state.import_runner = std::make_unique<imports::Runner>(
            *state.repo, *state.jobs, *state.llm_client, *state.import_service,
            [&state] { return state.llm_status.load() == llm::ProbeResult::Ok; }, extract_opts, classify_opts);
        state.import_service->on_change = [&state] { state.import_runner->wake(); };
        state.import_service->on_delete = [&state](const std::string& id) { state.import_runner->cancel_import(id); };
        state.db_up.store(true);
        applog::info("база ai подключена, импорт выписок включён", {{"event", "db_connected"}});

        std::thread([&state] { state.import_runner->run([&state] { return state.db_up.load(); }); }).detach();
        // Проба базы: статус и 503 видят, что Postgres пропал.
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(30));
            bool up = state.repo->ping();
            if (up != state.db_up.exchange(up)) {
                applog::warn(up ? "база ai снова доступна" : "база ai недоступна", {{"event", "db_probe"},
                                                                                     {"up", up}});
            }
        }
    }).detach();
}

// Чат (openspec/changes/add-chat-agent): провайдеры, wallet-mcp, обмен
// токена, история, промпт. Без WALLET_MCP_URL или AUTH_EXCHANGE_SECRET вид
// chat выключен (503 unavailable), остальное работает как раньше. Без
// prompts/chat.txt сервис не стартует — как без expense.txt.
bool setup_chat(AppState& state, const std::string& prompt_dir, const std::string& auth_service_url) {
    llm::Prompt chat_prompt;
    try {
        chat_prompt = llm::load_prompt(prompt_dir + "/chat.txt");
    } catch (const std::exception& e) {
        applog::error(e.what());
        return false;
    }

    std::string anthropic_key = env_or("ANTHROPIC_API_KEY", "");
    providers::Config pcfg;
    pcfg.default_provider = env_or("AI_DEFAULT_PROVIDER", providers::kLmStudio);
    pcfg.llm_configured = !state.llm.url.empty();
    pcfg.claude_configured = !anthropic_key.empty();
    pcfg.claude_allowed = providers::parse_allowed_users(env_or("ANTHROPIC_ALLOWED_USERS", ""));
    state.providers = std::make_unique<providers::Registry>(pcfg);
    if (state.providers->default_provider() != pcfg.default_provider) {
        applog::error("AI_DEFAULT_PROVIDER должен быть локальным провайдером (lmstudio), получено: " +
                      pcfg.default_provider + " — беру lmstudio");
    }
    state.credentials = std::make_unique<providers::CredentialResolver>(state.llm.api_key, anthropic_key);

    chat::OpenAiConfig ocfg;
    ocfg.url = state.llm.url;
    ocfg.model = state.llm.model;
    ocfg.max_tokens = env_int("LLM_MAX_TOKENS_CHAT", 1024);
    ocfg.reasoning_effort = env_or("LLM_REASONING_CHAT", "none");
    if (ocfg.reasoning_effort == "default") ocfg.reasoning_effort.clear();
    state.providers->set_model(providers::kLmStudio, chat::make_openai_model(ocfg));

    chat::AnthropicConfig acfg;
    acfg.model = env_or("ANTHROPIC_MODEL", acfg.model);
    acfg.max_tokens = env_int("ANTHROPIC_MAX_TOKENS", acfg.max_tokens);
    acfg.effort = env_or("ANTHROPIC_EFFORT", acfg.effort);
    acfg.fallbacks = env_or("ANTHROPIC_FALLBACKS", "default") != "off";
    state.providers->set_model(providers::kClaude, chat::make_anthropic_model(acfg));

    std::string mcp_url = env_or("WALLET_MCP_URL", "");
    std::string exchange_secret = env_or("AUTH_EXCHANGE_SECRET", "");
    if (!mcp_url.empty() && mcp::split_url(mcp_url).origin.empty()) {
        applog::error("WALLET_MCP_URL должен быть вида http://wallet-mcp:8088/api/mcp/, получено: " + mcp_url);
        return false;
    }
    state.chat_enabled = !mcp_url.empty() && !exchange_secret.empty();
    // Вызовы к wallet-mcp — mTLS, когда весь контур на INTERNAL_MTLS=true (шаг 7).
    mcp::Config mcp_cfg;
    mcp_cfg.url = mcp_url;
    mcp_cfg.tls = nettls::internal_client_config(nettls::settings_from_env());
    state.mcp = mcp::make_http_client(mcp_cfg);
    // /internal/token/exchange — на служебный порт google-auth, если задан
    // AUTH_INTERNAL_URL (change add-internal-mtls, D11); JWKS — с публичного.
    std::string auth_internal_url = strip_trailing_slash(env_or("AUTH_INTERNAL_URL", ""));
    if (auth_internal_url.empty()) auth_internal_url = auth_service_url;
    // Взаимный TLS к служебному порту google-auth (change add-internal-mtls, шаг 5): заданы
    // TLS_CERT/TLS_KEY/TLS_CA — обмен идёт по https с клиентским сертификатом. Задано не всё
    // или файлы нечитаемы — ошибка старта, а не молчаливый возврат на HTTP.
    auto tls_loaded = nettls::config_from_env();
    if (!tls_loaded.error.empty()) {
        applog::error(tls_loaded.error);
        return false;
    }
    if (tls_loaded.config.enabled()) {
        std::string tls_error;
        if (!nettls::make_client(auth_internal_url, tls_loaded.config, &tls_error)) {
            applog::error(tls_error);
            return false;
        }
    }
    auth_exchange::Config exchange_cfg;
    exchange_cfg.auth_url = auth_internal_url;
    exchange_cfg.secret = exchange_secret;
    exchange_cfg.tls = tls_loaded.config;
    state.auth_exchange = auth_exchange::make_http_client(std::move(exchange_cfg));
    applog::info(std::string("chat: обмен токена идёт на ") + auth_internal_url +
                 (tls_loaded.config.enabled() ? " (mTLS)" : " (HTTP)"));

    state.conversations = std::make_unique<chat::Conversations>(
        static_cast<std::size_t>(std::max(0, env_int("AI_CHAT_HISTORY_TURNS", 6))),
        std::chrono::seconds(env_int("AI_CHAT_HISTORY_TTL_SECS", 1800)));

    state.chat_agent = std::make_unique<chat::Agent>();
    state.chat_agent->mcp = state.mcp.get();
    state.chat_agent->registry = state.providers.get();
    state.chat_agent->credentials = state.credentials.get();
    state.chat_agent->conversations = state.conversations.get();
    state.chat_agent->prompt = chat_prompt;
    state.chat_agent->cfg.max_steps = std::max(1, env_int("AI_CHAT_MAX_STEPS", 5));
    state.chat_agent->cfg.timeout_ms = env_int("AI_JOB_TIMEOUT_SECS_CHAT", 120) * 1000;
    state.chat_agent->cfg.tool_result_max_chars =
        static_cast<std::size_t>(std::max(0, env_int("AI_CHAT_TOOL_RESULT_MAX_CHARS", 6000)));

    // Ключи в журнал не пишем — только настроены ли они.
    nlohmann::json details = {{"event", "chat_config"},
                              {"enabled", state.chat_enabled},
                              {"prompt_version", chat_prompt.version},
                              {"claude", pcfg.claude_configured},
                              {"claude_model", acfg.model},
                              {"default_provider", state.providers->default_provider()}};
    if (state.chat_enabled) {
        applog::info("чат включён", details);
    } else {
        applog::warn("WALLET_MCP_URL или AUTH_EXCHANGE_SECRET не заданы — вид chat выключен", details);
    }
    return true;
}

} // namespace

int main() {
    dotenv::load(".env");

    std::string log_dir = env_or("LOG_DIR", "");
    if (log_dir == "stdout" || log_dir == "-") log_dir.clear();
    applog::init(log_dir, "wallet-ai");
    metrics::set_build_info(version::kService, version::kVersion, version::kBuild,
                            version::kGitCommit);

    AppState state;

    std::string auth_service_url = strip_trailing_slash(
        env_required("AUTH_SERVICE_URL", "адрес auth-сервиса, например http://127.0.0.1:8080"));
    state.jwks = std::make_unique<jwks::Cache>(auth_service_url);

    state.llm.url = strip_trailing_slash(env_or("LLM_URL", ""));
    state.llm.model = env_or("LLM_MODEL", "");
    state.llm.api_key = env_or("LLM_API_KEY", "");
    state.llm.timeout_ms = std::stoi(env_or("LLM_TIMEOUT_MS", "15000"));
    if (!state.llm.url.empty() && state.llm.model.empty()) {
        applog::error("LLM_MODEL must be set when LLM_URL is set — id из GET {LLM_URL}/models (см. README.md)");
        return 1;
    }
    if (!state.llm.url.empty() && llm::split_base_url(state.llm.url).origin.empty()) {
        applog::error("LLM_URL должен быть вида http://host:port/v1, получено: " + state.llm.url);
        return 1;
    }
    // Промпты — файлы рядом с исполняемым файлом (как openapi.yaml): правка
    // без пересборки, нужен рестарт. Нет файла — не стартуем: без промпта
    // сервис бесполезен, а молча работать на чём-то ещё хуже.
    std::string prompt_dir = strip_trailing_slash(env_or("LLM_PROMPT_DIR", "prompts"));
    try {
        state.expense_prompt = llm::load_prompt(prompt_dir + "/expense.txt");
    } catch (const std::exception& e) {
        applog::error(e.what());
        return 1;
    }
    int probe_interval_secs = std::stoi(env_or("LLM_PROBE_INTERVAL_SECS", "60"));
    if (probe_interval_secs < 1) probe_interval_secs = 60;

    state.reports = reports::make_http_api(
        strip_trailing_slash(env_required("WALLET_REPORT_URL", "адрес wallet-report, например http://127.0.0.1:8084")),
        "ai_reports_errors_total", nettls::internal_client_config(nettls::settings_from_env()));
    state.llm_client = llm::make_http_client(state.llm, state.expense_prompt);

    // Вид задания parse_expense (TODO_wallet_ai.md, §3, §5): сколько думать,
    // запас токенов под рассуждения, дедлайн генерации.
    state.parse_expense_opts.reasoning_effort = env_or("LLM_REASONING_PARSE_EXPENSE", "none");
    if (state.parse_expense_opts.reasoning_effort == "default") state.parse_expense_opts.reasoning_effort.clear();
    state.parse_expense_opts.max_tokens = std::stoi(env_or("LLM_MAX_TOKENS_PARSE_EXPENSE", "512"));
    state.parse_expense_opts.timeout_ms = std::stoi(env_or("AI_JOB_TIMEOUT_SECS_PARSE_EXPENSE", "60")) * 1000;

    jobs::Limits limits;
    limits.max_queued_interactive = static_cast<std::size_t>(std::stoi(env_or("AI_QUEUE_MAX", "20")));
    limits.max_active_per_user = static_cast<std::size_t>(std::stoi(env_or("AI_MAX_ACTIVE_PER_USER", "3")));
    limits.max_per_minute = std::stoi(env_or("LLM_MAX_PER_MINUTE", "10"));
    limits.ttl = std::chrono::seconds(std::stoi(env_or("AI_JOB_TTL_SECS", "600")));
    limits.max_events = static_cast<std::size_t>(std::max(10, env_int("AI_STREAM_MAX_EVENTS", 2000)));
    state.jobs = std::make_unique<jobs::Store>(limits);

    // Поток событий chat (chat-sse-events): выключен по умолчанию, пока гейтвей
    // не умеет проксировать text/event-stream.
    state.stream_enabled = env_or("AI_STREAM_ENABLED", "false") == "true";
    state.stream_max = std::max(1, env_int("AI_STREAM_MAX", 20));
    state.streams = std::make_unique<aiapi::StreamGate>(state.stream_max,
                                                        std::max(1, env_int("AI_STREAM_MAX_PER_USER", 3)));
    state.stream_ping = std::chrono::seconds(std::max(1, env_int("AI_STREAM_PING_SECS", 15)));

    if (!setup_chat(state, prompt_dir, auth_service_url)) return 1;
    setup_imports(state, prompt_dir, env_or("DATABASE_URL", ""));

    // Воркеры локальной полосы = одновременные запросы к GPU (§4): на одной
    // видеокарте — 1. Облачная полоса (Claude) — свои воркеры, GPU не ждёт.
    int workers = std::max(1, std::stoi(env_or("LLM_MAX_CONCURRENT", "1")));
    for (int i = 0; i < workers; ++i) {
        std::thread([&state] { aiapi::run_worker(state, jobs::Lane::Local); }).detach();
    }
    int cloud_workers = std::max(1, env_int("AI_CLOUD_MAX_CONCURRENT", 2));
    for (int i = 0; i < cloud_workers; ++i) {
        std::thread([&state] { aiapi::run_worker(state, jobs::Lane::Cloud); }).detach();
    }
    // Завершённые задания живут AI_JOB_TTL_SECS — потом удаляются; истёкшие
    // диалоги чата — тем же потоком.
    std::thread([&state] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(30));
            state.jobs->sweep();
            state.conversations->sweep(std::chrono::steady_clock::now());
        }
    }).detach();

    // Проба LLM: сразу при старте (LLM необязательна — недоступна, значит
    // status.enabled=false, сервис всё равно стартует) и дальше в фоне.
    auto probe = llm::make_http_probe(state.llm);
    set_llm_status(state, probe->probe());
    std::thread([&state, probe = std::move(probe), probe_interval_secs]() {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(probe_interval_secs));
            set_llm_status(state, probe->probe());
        }
    }).detach();

    std::string host = env_or("HOST", "127.0.0.1");
    int port = std::stoi(env_or("PORT", "8087"));

    // Взаимный TLS внутри контура (change add-internal-mtls, шаг 7): INTERNAL_MTLS=true — сервер
    // требует клиентский сертификат от CA контура; иначе обычный HTTP, как раньше. Неполные TLS_*
    // или нечитаемые файлы — ошибка старта, а не молчаливый возврат на HTTP.
    auto tls_settings = nettls::settings_from_env();
    if (!tls_settings.error.empty()) {
        applog::error(tls_settings.error);
        return 1;
    }
    std::string tls_error;
    auto svr_owner = nettls::make_server(nettls::server_config(tls_settings), &tls_error);
    if (!svr_owner) {
        applog::error(tls_error);
        return 1;
    }
    httplib::Server& svr = *svr_owner;
    if (tls_settings.serve) applog::info("mTLS: сервер требует клиентский сертификат (INTERNAL_MTLS=true)");
    svr.set_pre_routing_handler([&state](const httplib::Request& req, httplib::Response& res) {
        handle_pre_routing(req, res);
        return authz::gate(req, res, *state.jwks);
    });
    if (state.stream_enabled) {
        // Каждый открытый поток держит поток пула: пул растёт на AI_STREAM_MAX,
        // чтобы потоки не вытесняли обычные запросы.
        const std::size_t n = CPPHTTPLIB_THREAD_POOL_COUNT + static_cast<std::size_t>(state.stream_max);
        svr.new_task_queue = [n] { return new httplib::ThreadPool(n, n * 4); };
    }
    // Выписка до 5 МБ в base64 (D9) — с запасом на JSON вокруг.
    svr.set_payload_max_length(8u * 1024 * 1024);
    aiapi::register_routes(svr, state);
    imports::register_routes(svr, state);
    docsapi::register_routes(svr); // GET /openapi.yaml, /docs, /healthz, /metrics, /version

    svr.set_exception_handler([](const httplib::Request& req, httplib::Response& res, std::exception_ptr ep) {
        std::string message = "internal error";
        try {
            if (ep) std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            message = e.what();
        }
        applog::error("unhandled exception: " + req.method + " " + req.path + " -> " + message);
        res.status = 500;
        res.set_content(nlohmann::json{{"error", "internal server error"}}.dump(), "application/json");
    });

    svr.set_logger([](const httplib::Request& req, const httplib::Response& res) {
        metrics::observe_http_request(req.method,
                                      applog::current_route().empty() ? "(unset)" : applog::current_route(),
                                      res.status, applog::request_duration_ms());
        if (req.path == "/healthz" || req.path == "/metrics") {
            applog::clear_request_context();
            return;
        }
        applog::info(req.method + " " + req.path + " -> " + std::to_string(res.status),
                     {{"event", "request_finished"}, {"duration_ms", applog::request_duration_ms()}});
        applog::clear_request_context();
    });

    applog::info("wallet-ai v" + std::string(version::kBuild) + " (" + std::string(version::kGitCommit) +
                 ") listening on http://" + host + ":" + std::to_string(port) + " (auth-сервис: " + auth_service_url +
                 ", LLM: " + (state.llm.url.empty() ? "выключена" : state.llm.url + " / " + state.llm.model) +
                 ", промпт: " + state.expense_prompt.version + ", чат: " +
                 (state.chat_enabled ? "включён" : "выключен") + ")");
    if (!svr.listen(host, port)) {
        applog::error("не удалось запустить сервер на " + host + ":" + std::to_string(port) +
                      " (порт занят или недоступен?)");
        return 1;
    }
    return 0;
}
