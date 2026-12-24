-- Правила переводов и игнора прежний код не знает — они теряются.
UPDATE statement_row SET decision = 'skip' WHERE decision = 'ignore';
ALTER TABLE statement_row
    DROP CONSTRAINT statement_row_decision_check,
    ADD CONSTRAINT statement_row_decision_check CHECK (decision IN ('include', 'skip', 'duplicate')),
    DROP COLUMN rule_ignore,
    DROP COLUMN ref,
    DROP COLUMN source_type,
    DROP COLUMN same_currency,
    DROP COLUMN counter_source,
    DROP COLUMN counter_wallet_uuid,
    DROP COLUMN flow;

DELETE FROM statement_rule WHERE key_kind <> 'pattern' OR action <> 'category';
ALTER INDEX statement_rule_user_updated_idx RENAME TO merchant_rule_user_updated_idx;
ALTER TABLE statement_rule
    DROP CONSTRAINT statement_rule_pkey,
    DROP CONSTRAINT statement_rule_target_check,
    DROP COLUMN key_kind,
    DROP COLUMN action,
    ALTER COLUMN target_uuid SET NOT NULL;
ALTER TABLE statement_rule RENAME COLUMN target_uuid TO category_uuid;
ALTER TABLE statement_rule RENAME COLUMN key TO pattern;
ALTER TABLE statement_rule ADD CONSTRAINT merchant_rule_pkey PRIMARY KEY (user_id, pattern);
ALTER TABLE statement_rule RENAME TO merchant_rule;
