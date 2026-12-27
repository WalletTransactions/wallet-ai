// Публичное API /api/ai/* (org/docs/TODO_wallet_ai.md, §3):
//   GET    /api/ai/status            — включён ли ИИ и что умеет
//   POST   /api/ai/jobs              — создать задание -> 202 {job_id}
//   GET    /api/ai/jobs/{id}?wait=N  — статус и результат, long-poll ≤ 25 с
//   DELETE /api/ai/jobs/{id}         — отменить
//   GET/PUT /api/ai/settings         — провайдер чата и согласие (add-chat-agent)
// и воркеры, которые выполняют задания: LLM_MAX_CONCURRENT на локальной
// полосе, AI_CLOUD_MAX_CONCURRENT на облачной (main.cpp).
#pragma once

#include "app_state.hpp"
#include "httplib.h"
#include "nlohmann/json.hpp"
#include "parse_expense.hpp"
#include "providers.hpp"
#include "session.hpp"

namespace aiapi {

// Дольше держать GET нельзя: у гейтвея read-таймаут к апстриму 30 с.
inline constexpr int kMaxWaitSecs = 25;

// Пределы окна потока событий, мс (GET /events?window_ms=).
inline constexpr int kMinStreamWindowMs = 100;
inline constexpr int kMaxStreamWindowMs = 60000;

// Тело GET /api/ai/status — чистая функция для тестов.
// enabled — LLM настроена и отвечает с нужной моделью; features — виды
// заданий, которые сейчас можно создать.
// statement_import — импорт выписок настроен и база ai отвечает; в features
// он попадает только вместе с включённым ИИ.
// chat — вид chat включён конфигурацией (WALLET_MCP_URL, AUTH_EXCHANGE_SECRET);
// в features он попадает тоже только вместе с включённым ИИ.
nlohmann::json status_json(const llm::Config& cfg, llm::ProbeResult status, bool statement_import = false,
                           bool chat = false);

// Снимок задания для GET — чистая функция.
nlohmann::json job_json(const jobs::Job& job);

// DELETE /api/ai/account: стирает всё, что сервис хранит о пользователе.
// Повтор безопасен: 204 и когда стирать нечего; 503 — база не отвечает.
providers::Reply delete_account_data(AppState& state, const std::string& user_id);

void register_routes(httplib::Server& svr, AppState& state);

// GET /api/ai/jobs/{id}/events для проверенного пользователя (спека
// ai-chat-stream): 404 — чужое, истёкшее или не chat, либо поток выключен;
// 429 busy — лимит потоков; иначе text/event-stream с события after + 1.
// Без аутентификации — для юнит-тестов.
// window > 0 — поток закрывается сам через window, даже без done/error
// (клиент продолжит с Last-Event-ID); 0 — до завершения задания.
void stream_events(AppState& state, const std::string& job_id, const std::string& user_id, std::size_t after,
                   httplib::Response& res, std::chrono::milliseconds window = std::chrono::milliseconds(0));

// Создание задания chat для проверенного пользователя (тело POST
// /api/ai/jobs уже разобрано): проверка input, включение конфигурацией,
// провайдер и полоса, обмен токена. Без httplib — для юнит-тестов.
providers::Reply create_chat_job(AppState& state, const session::User& user, const nlohmann::json& input,
                                 const std::string& idempotency_key);

// Репозиторий настроек, если база ai отвечает; иначе nullptr.
providers::SettingsRepo* settings_repo(AppState& state);

// Обработчик задания по kind: parse_expense, виды из state.job_handlers
// (импорт выписки), неизвестный — failed: internal без вызова LLM.
parse_expense::Outcome run_job(AppState& state, const jobs::Job& job);

// Цикл воркера полосы lane: берёт задания, пока store не остановлен.
void run_worker(AppState& state, jobs::Lane lane = jobs::Lane::Local);

} // namespace aiapi
