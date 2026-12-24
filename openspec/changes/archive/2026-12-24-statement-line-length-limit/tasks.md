# Tasks

## 1. Клампинг строки
- [x] 1.1 `statement/textutil`: `kMaxStmtLineChars = 4096` + `clamp_line(line)` (обрезка по границе UTF-8)
- [x] 1.2 Клампинг на входе `amounts_in_line`, `dates_in_line`, `money_line`, `is_date_header`, `is_total_line` (`verify.cpp`) и `starts_with_date` (`chunk.cpp`)

## 2. Тест
- [x] 2.1 `tests/test_statement.cpp`: `clamp_line` (короткая / длинная / граница UTF-8) + построчные функции на 100 КБ-строке не падают

## 3. Сборка и выкат
- [x] 3.1 Сборка wallet-ai и `ctest` зелёные (CI, PR #42)
- [x] 3.2 rc-тег на конец линии, строка `ok` в history test — `v0.2.8-rc.1`, history `ok` 2026-12-24T06:24
- [x] 3.3 На test: импорт выписки со сверхдлинной строкой (40 000 цифр) → `202`, воркер жив, импорт `ready` (rows=1, обычные строки разобраны), `/healthz` `200`

## 4. Архив
- [x] 4.1 `openspec validate statement-line-length-limit --strict`
- [x] 4.2 Архивировать change после проверки на test
