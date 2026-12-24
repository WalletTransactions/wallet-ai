# Spec Delta

## MODIFIED Requirements

### Requirement: Группы строк
Ответ SHALL раскладывать строки по группам с числом строк в каждой: `ready`
(есть категория, а у перевода — второй кошелёк; проверки пройдены, не дубль), `needs_category`,
`possible_duplicate`, `check` (не прошла проверку суммы, даты или валюты),
`exists`, `imported`, `income` (доходы), `transfer` (переводы, которым не
хватает кошелька, направления или той же валюты), `ignored`, а также
`unparsed` — строки исходника
«не разобрано». У каждой строки есть номера и текст строк-источников.

#### Scenario: Сводка
- **WHEN** клиент открывает готовый импорт на 47 строк
- **THEN** в ответе `groups: {ready: 31, needs_category: 6, possible_duplicate: 3, check: 0, exists: 5, imported: 0, income: 1, transfer: 1, ignored: 0, unparsed: 1}` и строки с полем `group`

### Requirement: Правки строк
`PATCH /api/ai/imports/{id}/rows` SHALL принимать пачку правок `{row_id,
category_uuid?, amount?, date?, dir?, comment?,
decision?, counter_wallet_uuid?, flow?}`, где `decision` —
`include`, `skip`, `duplicate`, `ignore`. Правка суммы или даты снимает соответствующий
`check`, но сумма должна быть положительной, а дата — не в будущем. Ответ —
обновлённые строки и группы. Правки сохраняются в базе и переживают закрытие
страницы.

#### Scenario: Исправление суммы
- **WHEN** у строки `check: amount_not_in_text`, и пользователь указал сумму 1290.00
- **THEN** строка теряет `check`, получает `edited: true` и переходит в `ready` или `needs_category`

#### Scenario: Включить дубль
- **WHEN** пользователь ставит `decision: include` строке с `match: exists`
- **THEN** строка переходит в `ready` и войдёт в запись

### Requirement: Готовые операции
Для строк-расходов группы `ready` с `decision` не `skip` ответ SHALL содержать готовую
операцию: `uuid` (`op_uuid`), `date` (`YYYY-MM-DD 12:00:00`), `acc_fr_uuid`
(кошелёк импорта), `acc_to_uuid` (категория), `amount`, `comment` (описание из
выписки, обрезанное до 255 символов). Операция
перевода — в `statement-transfers`. Клиент шлёт их в `POST /sync/push` сам.

#### Scenario: Операция строки
- **WHEN** строка `YANDEX*GO`, 450.00, 2026-09-12, категория «Такси»
- **THEN** операция — `{uuid: <op_uuid>, date: "2026-09-12 12:00:00", acc_fr_uuid: <кошелёк>, acc_to_uuid: <Такси>, amount: "450.00", comment: "YANDEX*GO MOSCOW"}`
