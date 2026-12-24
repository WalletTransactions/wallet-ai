# Ограничение длины строки выписки перед regex

## Why

`std::regex` в libstdc++ компилируется в рекурсивный автомат: очень длинная
строка переполняет стек и роняет воркер импорта выписок (CWE-674, issue #38;
родственно критичной wallet-api#78). Строка выписки физически — десятки-сотни
символов, но `amounts_in_line`/`dates_in_line` и другие построчные функции
запускают regex по строке любой длины. Общий лимит текста (`max_chars = 300000`)
не спасает: одна строка в ~40 КБ цифр проходит под лимитом и валит `amount_re`.

## What Changes

- `clamp_line(line)` в `statement/textutil`: обрезка строки до
  `kMaxStmtLineChars = 4096` байт по границе кодовой точки UTF-8.
- Клампинг на входе каждой построчной функции с regex: `amounts_in_line`,
  `dates_in_line`, `money_line`, `is_date_header`, `is_total_line`
  (`statement/verify`) и `starts_with_date` (`statement/chunk`).
- Тест: гигантская строка → функции возвращают результат, воркер не падает.

## Impact

- Specs: `statement-import` (новое требование об устойчивости разбора).
- Code: `statement/textutil.{hpp,cpp}`, `statement/verify.cpp`,
  `statement/chunk.cpp`, `tests/test_statement.cpp`.
- Для реальных выписок поведение не меняется (строки короче 4096 байт).
