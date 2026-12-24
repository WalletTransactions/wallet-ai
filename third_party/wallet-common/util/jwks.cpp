#include "util/jwks.hpp"

#include "httplib.h"
#include "nlohmann/json.hpp"
#include "util/base64.hpp"
#include "util/log.hpp"

using nlohmann::json;

namespace jwks {

Cache::Cache(std::string auth_service_url) : Cache(std::move(auth_service_url), Tuning{}) {}

Cache::Cache(std::string auth_service_url, Tuning tuning)
    : auth_service_url_(std::move(auth_service_url)), tuning_(tuning) {
    // Загружаем сразу при старте (fail fast) — не тихо отклонять все токены
    // до первого промаха, а сразу увидеть в логе, что auth-сервис
    // недоступен/не отдаёт JWKS. Не фатально: не удалось — следующий find()
    // попробует ещё раз (maybe_refresh).
    std::unordered_map<std::string, PublicKey> fetched;
    bool ok = fetch_jwks(&fetched);
    if (ok) {
        // Два лока НЕ держим одновременно (иначе порядок data→refresh здесь
        // разошёлся бы с refresh→data в maybe_refresh() — инверсия порядка).
        {
            std::lock_guard<std::mutex> dlock(data_mutex_);
            merge_with_grace(fetched);
        }
        {
            std::lock_guard<std::mutex> rlock(refresh_mutex_);
            last_refresh_ = Clock::now();
        }
    }
    // При неуспехе last_refresh_ остаётся нулём — первый же промах обновит
    // немедленно, не дожидаясь min_refresh_interval.
}

bool Cache::fetch_jwks(std::unordered_map<std::string, PublicKey>* out) const {
    httplib::Client cli(auth_service_url_);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);

    // Если обновление случилось посреди обработки запроса (неизвестный kid),
    // applog::current_trace_id() вернёт trace_id ЭТОГО запроса (thread_local,
    // тот же поток) — в логах auth-сервиса будет видно, чьё обращение к JWKS
    // его вызвало. При старте процесса id ещё не выставлен — заголовка нет.
    httplib::Headers headers;
    std::string trace_id = applog::current_trace_id();
    if (!trace_id.empty()) headers.emplace("X-Trace-Id", trace_id);

    auto res = cli.Get("/.well-known/jwks.json", headers);
    if (!res || res->status != 200) {
        applog::error("не удалось получить JWKS с " + auth_service_url_ +
                      " — проверка токенов отклоняет неизвестные kid, пока auth-сервис недоступен");
        return false;
    }

    try {
        json body = json::parse(res->body);
        for (const auto& key : body.value("keys", json::array())) {
            std::string kid = key.at("kid").get<std::string>();
            PublicKey pk;
            pk.n = b64::decode(key.at("n").get<std::string>());
            pk.e = b64::decode(key.at("e").get<std::string>());
            (*out)[kid] = std::move(pk);
        }
    } catch (const std::exception& ex) {
        applog::error(std::string("не удалось разобрать JWKS с ") + auth_service_url_ + ": " +
                      ex.what());
        return false;
    }
    return true;
}

void Cache::merge_with_grace(std::unordered_map<std::string, PublicKey>& fetched) {
    const Clock::time_point now = Clock::now();

    // 1) Присутствующие в свежем JWKS ключи — обновить/добавить, снять пометку
    //    вывода, убрать из negative-cache (теперь известен).
    for (auto& [kid, pk] : fetched) {
        Entry& e = keys_[kid];
        e.key = std::move(pk);
        e.removed_at.reset();
        negative_.erase(kid);
    }

    // 2) Ключи, которых в свежем JWKS больше нет: пометить временем вывода
    //    (начать grace), а отжившие grace — удалить. Так refresh ЗАМЕНЯЕТ набор
    //    ключей содержимым JWKS, но с окном на токены «в полёте».
    for (auto it = keys_.begin(); it != keys_.end();) {
        const bool still_published = fetched.find(it->first) != fetched.end();
        if (still_published) {
            ++it;
            continue;
        }
        if (!it->second.removed_at) {
            it->second.removed_at = now; // только что выведен — начать grace
            ++it;
        } else if (now - *it->second.removed_at > tuning_.grace_window) {
            it = keys_.erase(it); // grace истёк — выкинуть
        } else {
            ++it;
        }
    }
}

void Cache::maybe_refresh() {
    // single-flight: пока один поток обновляет, другие промахнувшиеся потоки
    // ждут его результат (а не запускают каждый свой 5-секундный HTTP).
    std::lock_guard<std::mutex> rlock(refresh_mutex_);

    // Лимит частоты: если недавно уже ходили (успех ИЛИ неудача), не ходим
    // снова — шторм неизвестных kid даёт не больше одного обращения за интервал.
    if (Clock::now() - last_refresh_ < tuning_.min_refresh_interval) return;

    std::unordered_map<std::string, PublicKey> fetched;
    const bool ok = fetch_jwks(&fetched); // HTTP — БЕЗ data_mutex_
    last_refresh_ = Clock::now();         // лимитируем и успех, и неудачу
    if (!ok) return;

    std::lock_guard<std::mutex> dlock(data_mutex_);
    merge_with_grace(fetched);
}

std::optional<PublicKey> Cache::find(const std::string& kid) {
    {
        std::lock_guard<std::mutex> dlock(data_mutex_);
        const Clock::time_point now = Clock::now();

        auto it = keys_.find(kid);
        if (it != keys_.end()) {
            if (!it->second.removed_at || now - *it->second.removed_at <= tuning_.grace_window) {
                return it->second.key;
            }
            keys_.erase(it); // grace истёк — лениво удалить, считать промахом
        }

        // Недавно отклонённый неизвестный kid — не ходить в сеть (защита от
        // шторма случайных kid: каждый такой запрос иначе бы звал refresh).
        auto nit = negative_.find(kid);
        if (nit != negative_.end()) {
            if (now - nit->second <= tuning_.negative_ttl) return std::nullopt;
            negative_.erase(nit);
        }
    }

    // Промах по кэшу — возможно, ключ сменился (ротация) уже после того, как мы
    // закэшировали JWKS. Пробуем обновить (с лимитом частоты), НЕ держа лок
    // данных во время сети.
    maybe_refresh();

    std::lock_guard<std::mutex> dlock(data_mutex_);
    const Clock::time_point now = Clock::now();
    auto it = keys_.find(kid);
    if (it != keys_.end() &&
        (!it->second.removed_at || now - *it->second.removed_at <= tuning_.grace_window)) {
        return it->second.key;
    }

    // Всё ещё нет — отметить как отрицательный, чтобы повторы не звали refresh.
    // Память negative-cache ограничена: переполнение просто сбрасывает её
    // (повторные обращения всё равно лимитируются min_refresh_interval).
    if (negative_.size() >= tuning_.max_negative) negative_.clear();
    negative_[kid] = now;
    return std::nullopt;
}

} // namespace jwks
