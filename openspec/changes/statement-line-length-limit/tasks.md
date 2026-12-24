# Tasks

## 1. Клампинг строки
- [ ] 1.1 `statement/textutil`: `kMaxStmtLineChars = 4096` + `clamp_line(line)` (обрезка по границе UTF-8)
- [ ] 1.2 Клампинг на входе `amounts_in_line`, `dates_in_line`, `money_line`, `is_date_header`, `is_total_line` (`verify.cpp`) и `starts_with_date` (`chunk.cpp`)

## 2. Тест
- [ ] 2.1 `tests/test_statement.cpp`: `clamp_line` (короткая / длинная / граница UTF-8) + построчные функции на 100 КБ-строке не падают

## 3. Сборка и выкат
- [ ] 3.1 Сборка wallet-ai и `ctest` зелёные (CI)
- [ ] 3.2 rc-тег на конец линии, строка `ok` в history test
- [ ] 3.3 На test: импорт выписки со сверхдлинной строкой не роняет воркер; обычный импорт работает

## 4. Архив
- [ ] 4.1 `openspec validate statement-line-length-limit --strict`
- [ ] 4.2 Архивировать change после проверки на test
