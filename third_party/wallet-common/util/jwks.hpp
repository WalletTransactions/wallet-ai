// Клиент публичных ключей auth-сервиса (GET /.well-known/jwks.json).
// Кэширует их в памяти — так проверка токена не требует похода в auth на
// каждый запрос (см. README, "Как убрали общий секрет"). Не хранит НИКАКИХ
// секретов — только публичные n/e.
#pragma once

#include <chrono>
#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace jwks {

struct PublicKey {
    std::vector<unsigned char> n;
    std::vector<unsigned char> e;
};

class Cache {
public:
    // Настройки поведения кэша. По умолчанию — безопасные для боевого
    // контура; тесты подставляют крошечные интервалы, чтобы проверять
    // лимит, negative-cache и grace детерминированно.
    struct Tuning {
        // Не ходить за JWKS чаще одного раза в этот интервал (лимит частоты
        // обновления — защищает auth-сервис и этот процесс от шторма
        // неизвестных kid). По умолчанию 10 с.
        std::chrono::milliseconds min_refresh_interval{std::chrono::seconds(10)};
        // Неизвестный kid после неудачного поиска отклоняется из negative-cache
        // без похода в сеть этот срок. По умолчанию 30 с.
        std::chrono::milliseconds negative_ttl{std::chrono::seconds(30)};
        // Выведенный из JWKS ключ ещё принимается этот срок (grace), чтобы
        // токены «в полёте», подписанные только что сменённым ключом, прошли.
        // По умолчанию 5 мин.
        std::chrono::milliseconds grace_window{std::chrono::minutes(5)};
        // Предел числа записей negative-cache — чтобы поток случайных kid не
        // разрастил память. По умолчанию 1024.
        std::size_t max_negative{1024};
    };

    explicit Cache(std::string auth_service_url);
    Cache(std::string auth_service_url, Tuning tuning);

    // nullopt — ключ с таким kid не нашёлся даже после попытки обновить JWKS
    // (auth-сервис недоступен, либо это правда неизвестный/битый kid).
    // Потокобезопасно. Сеть НЕ держит общий лок данных: проверка токена с
    // известным kid никогда не блокируется сетевым обновлением.
    std::optional<PublicKey> find(const std::string& kid);

private:
    using Clock = std::chrono::steady_clock;

    struct Entry {
        PublicKey key;
        // Выставляется, когда ключа не стало в свежем JWKS: он ещё валиден
        // в течение grace_window, потом удаляется.
        std::optional<Clock::time_point> removed_at;
    };

    // HTTP-запрос к auth-сервису. Ничего из состояния кэша не трогает (только
    // неизменяемый auth_service_url_) — безопасно звать вне всех локов.
    bool fetch_jwks(std::unordered_map<std::string, PublicKey>* out) const;
    // Лимитированное по частоте single-flight обновление: HTTP идёт БЕЗ
    // удержания data_mutex_, под refresh_mutex_.
    void maybe_refresh();
    // Слить свежий JWKS в кэш: присутствующие ключи обновить/добавить,
    // отсутствующие пометить временем вывода (grace) и удалить по истечении.
    // Вызывается под data_mutex_.
    void merge_with_grace(std::unordered_map<std::string, PublicKey>& fetched);

    std::string auth_service_url_;
    Tuning tuning_;

    // Данные кэша.
    std::mutex data_mutex_;
    std::unordered_map<std::string, Entry> keys_;
    std::unordered_map<std::string, Clock::time_point> negative_;

    // Single-flight и лимит частоты обновления; НЕ брать, держа data_mutex_.
    std::mutex refresh_mutex_;
    Clock::time_point last_refresh_{}; // ноль — первый промах обновит сразу
};

} // namespace jwks
