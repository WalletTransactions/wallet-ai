-- Правила продавцов в API (openspec/changes/merchant-rules-api, D1): стабильный
-- id для путей — в pattern бывают «/» и «*». Старый код id не знает и вставляет
-- строки без него: действует DEFAULT.
ALTER TABLE merchant_rule ADD COLUMN id uuid NOT NULL DEFAULT gen_random_uuid() UNIQUE;

-- Список «новые правки первыми» с курсором (updated_at, id) — D4.
CREATE INDEX merchant_rule_user_updated_idx ON merchant_rule (user_id, updated_at DESC, id DESC);
