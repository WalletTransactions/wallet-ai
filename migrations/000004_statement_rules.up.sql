-- Общие правила строк выписки (openspec/changes/add-statement-transfers, T2):
-- категория, перевод на кошелёк, игнор. Переименование, а не копия: id, права
-- роли сервиса и индекс списка остаются на месте.
ALTER TABLE merchant_rule RENAME TO statement_rule;
ALTER TABLE statement_rule RENAME COLUMN pattern TO key;
ALTER TABLE statement_rule RENAME COLUMN category_uuid TO target_uuid;
ALTER TABLE statement_rule
    ALTER COLUMN target_uuid DROP NOT NULL,
    ADD COLUMN key_kind text NOT NULL DEFAULT 'pattern' CHECK (key_kind IN ('pattern', 'ref', 'type')),
    ADD COLUMN action   text NOT NULL DEFAULT 'category' CHECK (action IN ('category', 'transfer', 'ignore'));
ALTER TABLE statement_rule
    ALTER COLUMN key_kind DROP DEFAULT,
    ALTER COLUMN action DROP DEFAULT,
    ADD CONSTRAINT statement_rule_target_check CHECK ((action = 'ignore') = (target_uuid IS NULL)),
    DROP CONSTRAINT merchant_rule_pkey,
    ADD CONSTRAINT statement_rule_pkey PRIMARY KEY (user_id, key_kind, key);
ALTER INDEX merchant_rule_user_updated_idx RENAME TO statement_rule_user_updated_idx;

-- Переводы (T5). ref — только 4 последние цифры номера договора или счёта.
ALTER TABLE statement_row
    ADD COLUMN flow                text CHECK (flow IN ('in', 'out')),
    ADD COLUMN counter_wallet_uuid uuid,
    ADD COLUMN counter_source      text CHECK (counter_source IN ('rule', 'manual')),
    ADD COLUMN same_currency       boolean NOT NULL DEFAULT false,
    ADD COLUMN source_type         text,
    ADD COLUMN ref                 text,
    -- on — игнор по правилу; off — пользователь вернул строку.
    ADD COLUMN rule_ignore         text CHECK (rule_ignore IN ('on', 'off')),
    DROP CONSTRAINT statement_row_decision_check,
    ADD CONSTRAINT statement_row_decision_check CHECK (decision IN ('include', 'skip', 'duplicate', 'ignore'));
