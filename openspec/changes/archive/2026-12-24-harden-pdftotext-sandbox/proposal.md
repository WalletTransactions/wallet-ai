# Harden pdftotext sandbox

## Why
Дочерний `pdftotext` (`src/statement/source.cpp`, `pdf_to_text`: `fork` +
`execlp`) наследовал **всё окружение** родителя — `LLM_API_KEY`, ключ Anthropic,
`DATABASE_URL`, `AUTH_EXCHANGE_SECRET` — и **все открытые дескрипторы**
(соединения с БД, слушающий сокет, HTTP-сокеты к LLM, лог-файл); размер его
вывода не ограничивался при чтении (`out.append` в цикле). Вредоносный
«банковский PDF», пробивший уязвимость poppler, выполнившись в контексте
ребёнка, прочитал бы секреты из окружения и унаследованных дескрипторов либо
раздул бы память. Эксплуатируемой дыры сегодня нет (shell не запускается, есть
`RLIMIT_AS`, `alarm`, non-root) — это defence-in-depth. wallet-ai#39, CWE-200.

## What Changes
- `pdftotext` запускается с **минимальным окружением** (только `PATH`): в ребёнке
  перед `execlp` `environ` подменяется на `{PATH=/usr/bin:/bin, NULL}` — секретов
  в окружении нового процесса больше нет.
- Ребёнок **не наследует лишних дескрипторов**: после настройки stdin/stdout/
  stderr вызывается `closefrom(3)` — закрываются все дескрипторы, кроме 0/1/2.
- **Жёсткий потолок на размер вывода** `max_output_bytes` (по умолчанию 32 МБ):
  превышение → процесс убивается `SIGKILL`, `pdf_to_text` возвращает `nullopt`.
- Поведение на нормальных выписках не меняется (pdftotext по-прежнему находится в
  `PATH`, текст извлекается).

## Impact
- Spec: `statement-import` — требование «Извлечение текста из файла».
- Code: `src/statement/source.{hpp,cpp}`, тест `tests/test_statement.cpp`.
