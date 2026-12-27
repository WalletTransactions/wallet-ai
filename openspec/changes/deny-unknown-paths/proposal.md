# Неизвестный путь закрыт по умолчанию

Задача: [wallet-api#80](https://github.com/WalletTransactions/wallet-api/issues/80) (CWE-862, medium).

## Why

`authz::gate` пропускал запрос, если для пути не нашлось scope. Маршрут, забытый
в `required_scope()`, остался бы без проверки `aud`/`iss`/`scope`: его открыл бы
любой токен с верной подписью. Сейчас покрыты все маршруты, дыры нет.

## What Changes

- Открытые без токена пути перечислены явно (`authz::is_service_path`); любой
  другой путь без scope — `404` до хендлеров.
- Юнит-тест собирает маршруты из `src/` и падает, если маршрут не внесён.

## Capabilities

### Modified Capabilities

- `ai-access` — неизвестный путь закрыт.

## Impact

- `src/access.{hpp,cpp}`, `tests/test_route_coverage.cpp`, VERSION 0.4.2.
- Клиентов не трогает: неизвестный путь и раньше отвечал 404, теперь с JSON-телом.
