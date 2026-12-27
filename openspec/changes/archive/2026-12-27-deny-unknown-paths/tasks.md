# Tasks

## 1. Код
- [x] 1.1 `src/access.{hpp,cpp}`: `is_service_path`, в `gate` неизвестный путь → `404` `not_found`
- [x] 1.2 `tests/test_route_coverage.cpp`: все маршруты из `src/` покрыты; забытый маршрут роняет тест (проверено на копии исходников)

## 2. Выкатка
- [x] 2.1 CI зелёный, rc-тег `v0.4.2-rc.1`, `ok` в history test
- [x] 2.2 На test: служебные пути — `200`, API без токена — `401`, неизвестный путь — `404` `not_found`
