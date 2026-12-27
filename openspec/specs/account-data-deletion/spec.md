# account-data-deletion Specification

## Purpose
TBD - created by archiving change delete-account-data. Update Purpose after archive.

## Requirements

### Requirement: Удаление данных аккаунта
`DELETE /api/ai/account` SHALL стирать данные владельца токена: импорты с
текстом выписок, правила строк, отпечатки записанных операций, форматы с
примерами, настройки ИИ и согласия, результаты заданий и историю чата.
Незавершённые задания SHALL отменяться. Данные других пользователей не
затрагиваются.

#### Scenario: Данные есть
- **WHEN** пользователь с импортом, правилами и форматом вызывает `DELETE /api/ai/account`
- **THEN** ответ 204, и списки импортов, правил и форматов пусты

#### Scenario: Повтор
- **WHEN** запрос повторяется или данных не было
- **THEN** ответ 204

### Requirement: Отказ без базы
Если база настроена, но не отвечает, сервис SHALL отвечать 503 `unavailable`, а
не сообщать об успехе.

#### Scenario: База недоступна
- **WHEN** Postgres не отвечает во время `DELETE /api/ai/account`
- **THEN** ответ 503, и запрос можно повторить
