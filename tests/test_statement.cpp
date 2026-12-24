// Чистые функции импорта выписок: проверка, нарезка, pattern, отпечатки,
// профили, извлечение текста (openspec/changes/add-statement-import).
#include <algorithm>
#include <cstdio>
#include <set>

#include "llm_client.hpp"
#include "statement/chunk.hpp"
#include "statement/pattern.hpp"
#include "statement/profiles.hpp"
#include "statement/source.hpp"
#include "statement/textutil.hpp"
#include "statement/verify.hpp"
#include "test_framework.hpp"

using namespace stmt;

namespace {

std::vector<long long> cents(const std::string& line) {
    std::vector<long long> out;
    for (const auto& a : amounts_in_line(line)) out.push_back(a.cents);
    return out;
}

bool has(const std::vector<long long>& v, long long x) { return std::find(v.begin(), v.end(), x) != v.end(); }

// Минимальный PDF с одной строкой текста (или без текста) — pdftotext
// восстанавливает xref сам, смещения не нужны точными.
std::string tiny_pdf(const std::string& text) {
    std::string stream = text.empty() ? "" : "BT /F1 12 Tf 72 720 Td (" + text + ") Tj ET";
    std::string pdf = "%PDF-1.4\n";
    pdf += "1 0 obj << /Type /Catalog /Pages 2 0 R >> endobj\n";
    pdf += "2 0 obj << /Type /Pages /Kids [3 0 R] /Count 1 >> endobj\n";
    pdf += "3 0 obj << /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R "
           "/Resources << /Font << /F1 5 0 R >> >> >> endobj\n";
    pdf += "4 0 obj << /Length " + std::to_string(stream.size()) + " >> stream\n" + stream + "\nendstream endobj\n";
    pdf += "5 0 obj << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> endobj\n";
    pdf += "trailer << /Root 1 0 R >>\n%%EOF\n";
    return pdf;
}

std::string b64(const std::string& s) {
    static const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    unsigned buf = 0;
    int bits = 0;
    for (unsigned char c : s) {
        buf = (buf << 8) | c;
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            out.push_back(a[(buf >> bits) & 0x3F]);
        }
    }
    if (bits > 0) out.push_back(a[(buf << (6 - bits)) & 0x3F]);
    while (out.size() % 4 != 0) out.push_back('=');
    return out;
}

VerifyContext ctx_for(const std::vector<std::string>& lines, const std::string& today = "2026-10-22") {
    VerifyContext c;
    c.lines = &lines;
    c.chunk_first = 1;
    c.chunk_last = static_cast<int>(lines.size());
    c.today = today;
    c.wallet_currency = "RUB";
    return c;
}

} // namespace

TEST(text_case_and_utf8) {
    CHECK_EQ(upper("Yandex такси ёж"), std::string("YANDEX ТАКСИ ЁЖ"));
    CHECK_EQ(lower("ИТОГО Ё"), std::string("итого ё"));
    CHECK(valid_utf8("привет"));
    CHECK(!valid_utf8("\xCF\xF0\xE8"));
    CHECK_EQ(cp1251_to_utf8("\xCF\xF0\xE8\xE2\xE5\xF2 \xA8"), std::string("Привет Ё"));
    CHECK_EQ(decode_text("\xEF\xBB\xBFдата"), std::string("дата"));
    CHECK_EQ(decode_text("\xC4\xE0\xF2\xE0"), std::string("Дата"));
    CHECK_EQ(normalize_spaces("1\xC2\xA0" "290,00"), std::string("1 290,00"));
}

TEST(amounts_and_dates_in_line) {
    // Дата в начале строки — не сумма; остаток — тоже сумма, его отсекает профиль/модель.
    auto a = amounts_in_line("12.09 KOFE -200,00 15 300,00");
    REQUIRE(a.size() >= 2u);
    CHECK_EQ(a[0].cents, 20000LL);
    CHECK(a[0].sign == '-');
    CHECK(has(cents("12.09 KOFE -200,00 15 300,00"), 1530000));
    CHECK(!has(cents("12.09 KOFE -200,00"), 1209));
    CHECK(has(cents("15.09 APTEKA 36.6 -1\xC2\xA0" "290,00"), 129000));
    CHECK(has(cents("Payment 1,290.00 USD"), 129000));
    CHECK(has(cents("12.09.2026 14:05 YANDEX*GO −450,00 ₽"), 45000));
    CHECK(!has(cents("12.09.2026 14:05 YANDEX*GO −450,00 ₽"), 1209));

    CHECK_EQ(*parse_amount("1 290,00"), 129000LL);
    CHECK_EQ(*parse_amount("1,290.00"), 129000LL);
    CHECK_EQ(*parse_amount("-450"), 45000LL);
    CHECK_EQ(*parse_amount("12.5"), 1250LL);
    CHECK(!parse_amount("abc"));
    CHECK_EQ(format_cents(129000), std::string("1290.00"));

    auto d = dates_in_line("12 сентября 2026, суббота");
    REQUIRE(d.size() == 1u);
    CHECK(d[0].y == 2026 && d[0].m == 9 && d[0].d == 12);
    CHECK(dates_in_line("12.09.26 KOFE")[0].y == 2026);
    CHECK(dates_in_line("2026-09-12 KOFE")[0].d == 12);
    CHECK(dates_in_line("12.09 KOFE")[0].y == 0);
    CHECK(dates_in_line("12.09 KOFE", {"DD.MM.YYYY"}).empty());

    CHECK(is_date_header("12 сентября 2026, суббота"));
    CHECK(is_date_header("12.09.2026"));
    CHECK(!is_date_header("12.09 KOFE"));
    CHECK(!is_date_header("12.09 KOFE 200,00"));

    CHECK(money_line("Итого расходов: 45 300,00"));
    CHECK(is_total_line("Итого расходов: 45 300,00", {}));
    CHECK(is_total_line("Исходящий ОСТАТОК 10,00", {}));
    CHECK(!is_total_line("04.10.2026 04.10.2026 +16 721.85 ₽ Проценты на остаток 3841", {}));
    CHECK(is_total_line("Кешбэк за месяц 120,00", {"кешбэк"}));
    CHECK(!money_line("APTEKA 36.6"));

    auto p = find_period({"Выписка по счёту", "за период с 01.09.2026 по 30.09.2026"});
    CHECK_EQ(p.from, std::string("2026-09-01"));
    CHECK_EQ(p.to, std::string("2026-09-30"));
}

TEST(statement_line_length_clamp) {
    // Короткая строка не меняется.
    CHECK_EQ(clamp_line("12.09 KOFE -200,00"), std::string("12.09 KOFE -200,00"));
    // Длинная — обрезается до предела.
    CHECK(clamp_line(std::string(100000, '9')).size() <= kMaxStmtLineChars);
    // Граница кодовой точки UTF-8 не разрывается при обрезке.
    std::string many_e;
    for (int i = 0; i < 5000; ++i) many_e += "ё"; // 2 байта на символ
    std::string clamped = clamp_line(many_e);
    CHECK(clamped.size() <= kMaxStmtLineChars);
    CHECK(valid_utf8(clamped));

    // CWE-674 (issue #38): regex-функции не падают на гигантской строке. До
    // фикса std::regex уводил стек в переполнение примерно с 34 КБ символов.
    std::string huge;
    for (int i = 0; i < 50000; ++i) huge += "9 "; // 100 КБ, числа по одной цифре
    std::string attack = "12.09.2026 " + huge + "итого";
    (void)amounts_in_line(attack);
    (void)dates_in_line(attack);
    (void)money_line(attack);
    (void)is_date_header(attack);
    (void)is_total_line(attack, {});
    (void)starts_with_date(attack);
    CHECK(true); // дошли сюда без краха — клампинг перед regex сработал
}

TEST(verify_amount_and_date) {
    std::vector<std::string> lines = {"Выписка", "12.09 YANDEX*GO MOSCOW -450,00", "12.09 KOFE 1 290,00"};
    auto ctx = ctx_for(lines);

    auto ok = verify_row({{2}, "2026-09-12", "450.00", "expense", "", "YANDEX*GO MOSCOW"}, ctx);
    REQUIRE(ok.has_value());
    CHECK(ok->check.empty());
    CHECK_EQ(ok->amount, std::string("450.00"));

    // Модель ошиблась в сумме.
    auto wrong = verify_row({{3}, "2026-09-12", "1209.00", "expense", "", "KOFE"}, ctx);
    CHECK_EQ(wrong->check, std::string("amount_not_in_text"));

    // Выдуманная дата: в строке только «12.09».
    auto bad_date = verify_row({{3}, "2026-09-13", "1290.00", "expense", "", "KOFE"}, ctx);
    CHECK_EQ(bad_date->check, std::string("date_not_in_text"));

    // Будущее и старше 3 лет не подтверждаются.
    CHECK_EQ(verify_row({{2}, "2026-09-12", "450", "expense", "", "x"}, ctx_for(lines, "2026-09-01"))->check,
             std::string("date_not_in_text"));
    // Номер строки вне фрагмента — строку нечем подтвердить.
    CHECK(!verify_row({{99}, "2026-09-12", "450", "expense", "", "x"}, ctx).has_value());

    // Знак исходника перекрывает направление модели.
    CHECK_EQ(verify_row({{2}, "2026-09-12", "450", "income", "", "x"}, ctx)->dir, std::string("expense"));
}

TEST(verify_date_from_header_and_context) {
    std::vector<std::string> lines = {"12 сентября 2026", "KOFE 200,00", "APTEKA 300,00"};
    auto ctx = ctx_for(lines);
    CHECK(verify_row({{3}, "2026-09-12", "300", "expense", "", "APTEKA"}, ctx)->check.empty());

    // Фрагмент начинается без даты — контекст из прошлого фрагмента.
    std::vector<std::string> tail = {"KOFE 200,00"};
    auto c2 = ctx_for(tail);
    c2.date_context = "12.09.2026";
    CHECK(verify_row({{1}, "2026-09-12", "200", "expense", "", "KOFE"}, c2)->check.empty());
    c2.date_context.clear();
    CHECK_EQ(verify_row({{1}, "2026-09-12", "200", "expense", "", "KOFE"}, c2)->check, std::string("date_not_in_text"));
}

TEST(verify_currency_and_profile_rules) {
    std::vector<std::string> lines = {"12.09 CAFE PARIS EUR 12.50", "12.09 Списание MAGAZIN 300,00"};
    auto ctx = ctx_for(lines);
    CHECK_EQ(verify_row({{1}, "2026-09-12", "12.50", "expense", "", "CAFE PARIS"}, ctx)->check,
             std::string("currency_mismatch"));
    CHECK_EQ(verify_row({{1}, "2026-09-12", "12.50", "expense", "EUR", "CAFE PARIS"}, ctx)->currency,
             std::string("EUR"));
    ctx.rules.expense_word = "Списание";
    CHECK_EQ(verify_row({{2}, "2026-09-12", "300", "income", "", "MAGAZIN"}, ctx)->dir, std::string("expense"));
}

TEST(uncovered_lines_skip_totals) {
    std::vector<std::string> lines = {"15.09 APTEKA 36.6 -1 290,00", "Итого расходов: 45 300,00", "Шапка без сумм",
                                      "16.09 KOFE 200,00"};
    auto u = uncovered_lines(lines, 1, 4, {4}, {});
    CHECK_EQ(u.size(), 1u);
    CHECK_EQ(u[0], 1);
}

TEST(chunks_cut_before_dates_and_carry_context) {
    // Многострочные операции: дата на одной строке, описание с суммой — на следующей.
    std::vector<std::string> lines;
    for (int i = 1; i <= 20; ++i) {
        lines.push_back(std::to_string(10 + i % 18) + ".09.2026");
        lines.push_back("OPERATION NUMBER " + std::to_string(i) + " -1 000,00");
    }
    auto plans = plan_chunks(lines, 120);
    REQUIRE(plans.size() > 1u);
    for (const auto& p : plans) {
        CHECK(starts_with_date(lines[p.first_line - 1])); // операция целиком в одном фрагменте
    }
    CHECK_EQ(plans.back().last_line, static_cast<int>(lines.size()));
    CHECK(!plans[1].date_context.empty());

    // Шапка без сумм отдельным фрагментом не уходит; строка длиннее лимита — целиком.
    std::vector<std::string> mixed = {"Банк", "Клиент", std::string(300, 'x') + " 100,00"};
    auto p2 = plan_chunks(mixed, 50);
    REQUIRE(!p2.empty());
    CHECK_EQ(p2.back().last_line, 3);

    CHECK_EQ(numbered_text({"a", "b"}, 2, 2), std::string("2| b\n"));
    // Пробелы выравнивания pdftotext -layout сжимаются до двух — для LLM.
    CHECK_EQ(numbered_text({"26 Oct 2026      VOLI41          Approved     € -9.87   "}, 1, 1),
             std::string("1| 26 Oct 2026  VOLI41  Approved  € -9.87\n"));
    CHECK_EQ(llm::rows_max_tokens(12, 1800, 5000), 1700);
    CHECK_EQ(llm::rows_max_tokens(0, 0, 5000), 300);
    CHECK_EQ(llm::rows_max_tokens(30, 1800, 2400), 2400); // упёрлись в окно
    // Окно 8192: профиль 500, фрагмент 600 токенов — ответу 6328.
    CHECK_EQ(llm::rows_answer_room(8192, 500, 600), 6328);
    CHECK_EQ(llm::rows_answer_room(4096, 500, 3000), 300);
    // Фрагмент: настроенный, пока влезает с ответом; при 4096 профиль его урезает.
    CHECK_EQ(llm::extract_chunk_chars(3500, 600, 8192, 500), 3500u);
    CHECK_EQ(llm::extract_chunk_chars(3500, 600, 4096, 500), 2832u);
    CHECK_EQ(llm::extract_chunk_chars(3500, 600, 1024, 500), 600u);
}

TEST(pattern_and_fingerprint) {
    CHECK_EQ(pattern_of("Yandex*Go  MOSCOW RUS 4021"), std::string("YANDEX*GO"));
    CHECK_EQ(pattern_of("PYATEROCHKA 1234 SANKT-PETERBU RUS"), std::string("PYATEROCHKA"));
    CHECK_EQ(pattern_of("Перевод Иванову"), std::string("ПЕРЕВОД ИВАНОВУ"));
    CHECK_EQ(pattern_of("APTEKA 36.6"), std::string("APTEKA 36.6"));
    CHECK_EQ(pattern_of("APTEKA 36.6 MOSCOW RUS"), std::string("APTEKA 36.6"));
    // Wirex: префикс карты, город и страна через запятую, номер магазина и кассы (D12).
    CHECK_EQ(pattern_of("Card 7751 : AROMA 107 KASA 1,PODGORICA,MNE"), std::string("AROMA"));
    CHECK_EQ(pattern_of("Card 7751 : AROMA 7 KASA 1,KOTOR,MNE"), std::string("AROMA"));
    CHECK_EQ(pattern_of("Card 1111 : MARKETA41,NOVIGRAD,MNE"), pattern_of("Card 1111 : MARKETA10,NOVIGRAD,MNE"));
    CHECK_EQ(pattern_of("Card 1111 : MARKETA41,NOVIGRAD,MNE"), std::string("MARKETA"));
    CHECK_EQ(pattern_of("Card 1111 : Temu.com,Dublin 4,IRL"), std::string("TEMU"));
    CHECK_EQ(pattern_of("Card 1111 : DOBRA KUPOVINA KASA,STARIGRAD,MNE"), std::string("DOBRA KUPOVINA KASA"));
    CHECK_EQ(pattern_of("Card 1111 : APOTEKA ZDRAVLJE 2,NOVIGRAD,MNE"), std::string("APOTEKA ZDRAVLJE"));
    // Название с приклеенным номером остаётся, номер карты и договора — нет.
    CHECK_EQ(pattern_of("Payment in Sdek0737 MOSCOW RU"), std::string("PAYMENT IN SDEK"));
    CHECK_EQ(pattern_of("Внутренний перевод на договор 5107173931"), std::string("ВНУТРЕННИЙ ПЕРЕВОД НА ДОГОВОР"));
    CHECK_EQ(pattern_of("Перевод себе 3841"), std::string("ПЕРЕВОД СЕБЕ"));
    CHECK_EQ(pattern_of("TID12345 SHOP"), std::string("SHOP"));

    // Домен сети: одно правило на «VOLI41» и «WWW.VOLI.ME».
    CHECK_EQ(pattern_of("WWW.VOLI.ME"), std::string("VOLI"));
    CHECK_EQ(pattern_of("VOLI41"), std::string("VOLI"));
    CHECK_EQ(pattern_of("PLACANJE.EPCG.CO"), std::string("PLACANJE.EPCG"));
    CHECK_EQ(pattern_of("www.Amazon.com DUBLIN IRL"), std::string("AMAZON"));
    CHECK_EQ(pattern_of("SHOP.CO.ME"), std::string("SHOP"));
    CHECK_EQ(pattern_of("ОЗОН.RU"), std::string("ОЗОН"));
    // Точка в названии — не домен.
    CHECK_EQ(pattern_of("DR.MAX"), std::string("DR.MAX"));
    CHECK_EQ(pattern_of("YANDEX.EDA"), std::string("YANDEX.EDA"));
    CHECK_EQ(pattern_of("STUDIO 54.ME"), std::string("STUDIO 54.ME"));
    CHECK_EQ(pattern_of("WWW."), std::string("WWW."));
    CHECK_EQ(legacy_pattern("WWW.VOLI.ME"), std::string("WWW.VOLI.ME"));
    for (const char* p : {"WWW.VOLI.ME", "SHOP.CO.ME", "PLACANJE.EPCG.CO", "WWW.WWW.COM.ME", "DR.MAX"}) {
        CHECK_EQ(rule_pattern(rule_pattern(p)), rule_pattern(p));
    }

    auto a = fingerprint("w", "2026-09-12", "200.00", "expense", "KOFE", 0);
    CHECK_EQ(a, fingerprint("w", "2026-09-12", "200.00", "expense", "KOFE", 0)); // та же выписка — тот же
    CHECK(a != fingerprint("w", "2026-09-12", "200.00", "expense", "KOFE", 1));  // две одинаковые покупки
    CHECK_EQ(a.size(), 64u);
    CHECK_EQ(op_uuid(a), op_uuid(a));
    CHECK(op_uuid(a) != op_uuid(fingerprint("w", "2026-09-12", "200.00", "expense", "KOFE", 1)));
}

TEST(profile_parse_detect_and_budget) {
    const char* good = "# version: test-1\n# комментарий\nid: tbank\nname: ТБанк\n[signature]\nАО «ТБанк»\n"
                       "Дата операции\n[hints]\nПоследняя колонка — остаток, не сумма.\n[examples]\n"
                       "12.09 KOFE -200,00 15 300,00\n=> {\"date\":\"2026-09-12\",\"amount\":\"200.00\","
                       "\"dir\":\"expense\",\"description\":\"KOFE\"}\n[check]\nstop_words: Кешбэк\n"
                       "date_formats: DD.MM, DD.MM.YYYY\nexpense_word: Списание\n";
    auto p = parse_profile(good);
    CHECK_EQ(p.id, std::string("tbank"));
    CHECK_EQ(p.examples.size(), 1u);
    CHECK_EQ(p.check.stop_words.size(), 1u);
    CHECK_EQ(p.check.expense_word, std::string("Списание"));

    bool threw = false;
    try {
        parse_profile("id: sber\nname: Сбер\n[signature]\nСбербанк\n");
    } catch (const std::exception&) {
        threw = true; // нет # version:
    }
    CHECK(threw);

    auto other = p;
    other.id = "other";
    std::vector<std::string> head = {"АО «ТБанк»", "Дата операции | Сумма | Описание"};
    CHECK_EQ(matching_profiles({p}, head).size(), 1u);
    CHECK_EQ(matching_profiles({p, other}, head).size(), 2u); // ambiguous решает вызывающий
    CHECK(matching_profiles({p}, {"Сбербанк"}).empty());

    // CSV за два месяца — один отпечаток; другой заголовок — другой.
    auto f1 = format_fingerprint({"Дата;Сумма;Описание", "01.09.2026;100,00;A"}, true);
    auto f2 = format_fingerprint({"", "Дата;Сумма;Описание", "01.10.2026;5,00;B"}, true);
    CHECK_EQ(f1, f2);
    CHECK(f1 != format_fingerprint({"Date;Amount", "x"}, true));
    CHECK(!format_fingerprint({"Банк", "Дата операции  Сумма  Валюта  Описание"}, false).empty());
    CHECK(format_fingerprint({"Банк", "Привет"}, false).empty());

    // Бюджет: свои примеры раньше встроенных, всё в пределах max_tokens.
    std::vector<Example> own = {{"16.09 OWN 100,00", {{"date", "2026-09-16"}, {"amount", "100.00"},
                                                       {"dir", "expense"}, {"description", "OWN"}}}};
    auto prompt = profile_prompt(&p, own, 500);
    CHECK(prompt.find("остаток") != std::string::npos);
    CHECK(prompt.find("OWN") < prompt.find("KOFE"));
    CHECK(estimate_tokens(prompt) <= 500u);
    CHECK(estimate_tokens(profile_prompt(&p, own, 40)) <= 40u);
}

TEST(profile_files_in_repo_load) {
    auto profiles = load_profiles(std::string(WALLET_AI_SOURCE_DIR) + "/prompts/banks");
    for (const auto& p : profiles) {
        CHECK(!p.version.empty());
        CHECK(!p.signature.empty());
        CHECK(p.examples.size() <= 3u);
        CHECK(estimate_tokens(profile_prompt(&p, {}, 10000)) <= 500u); // целиком в бюджет AI_PROFILE_MAX_TOKENS
    }
    CHECK(find_profile(profiles, "tbank") != nullptr);
    CHECK(find_profile(profiles, "wirex") != nullptr);
}

TEST(dash_dates_money_lines_and_transfer_words) {
    auto d = dates_in_line("01-08-2026 15:58:01;Card Payment;X;-31;EUR;;;;2071.13;");
    REQUIRE(d.size() == 1u);
    CHECK_EQ(to_iso(d[0].y, d[0].m, d[0].d), std::string("2026-08-01"));
    CHECK_EQ(dates_in_line("01/08/2026 X").size(), 1u);
    CHECK(dates_in_line("01-08-2026", {"DD.MM.YYYY"}).empty());
    CHECK(dates_in_line("01-08-26 X").empty()); // без полного года — не дата
    CHECK(dates_in_line("2026-08-01").size() == 1u);
    // Дата и время не становятся суммами; «-31» без копеек — сумма строки с датой.
    CHECK(!has(cents("01-08-2026 15:58:01;Card Payment;X;-31;EUR;;;;2071;"), 2026));
    CHECK(money_line("03-08-2026 13:21:40;Card Payment;X;-5;EUR;;;;149;"));
    CHECK(!money_line("12.09.2026, суббота"));
    CHECK(!money_line("Card 1111 : CAFE -5"));

    std::vector<std::string> lines = {"19.10.2026 19.10.2026 +120 000.00 ₽ +120 000.00 ₽ Перевод себе 3841",
                                      "15.10.2026 15.10.2026 -755.00 ₽ -755.00 ₽ Payment in Sdek0737 2223"};
    auto ctx = ctx_for(lines);
    ctx.rules.transfer_words = {"перевод себе"};
    CHECK_EQ(verify_row({{1}, "2026-10-19", "120000.00", "income", "", "Перевод себе"}, ctx)->dir,
             std::string("transfer"));
    CHECK_EQ(verify_row({{2}, "2026-10-15", "755.00", "income", "", "Sdek"}, ctx)->dir, std::string("expense"));
}

TEST(utf16_csv_decoded) {
    std::string le;
    for (char c : std::string("Date;Amount\r\n01-08-2026;-31\r\n")) {
        le.push_back(c);
        le.push_back('\0');
    }
    CHECK_EQ(decode_text(le), std::string("Date;Amount\r\n01-08-2026;-31\r\n"));
    CHECK_EQ(decode_text(std::string("\xFF\xFE\x14\x04" "a", 6)), std::string("Дa")); // BOM LE, «a\0»
    CHECK_EQ(decode_text(std::string("\xFE\xFF\x04\x14\0" "a", 6)), std::string("Дa"));
    CHECK_EQ(decode_text("plain"), std::string("plain"));
}

TEST(columns_profile_parses_csv) {
    const char* text = "# version: c-1\nid: c\nname: C\n[signature]\ndate;type\n[columns]\ndelimiter: ;\n"
                       "date: Date | DD-MM-YYYY HH:MM:SS\namount: Amount\ndescription: Desc\ntype: Type\n"
                       "currency: Cur\n[types]\nCard Payment: expense\nExchange: transfer\n";
    auto p = parse_profile(text);
    CHECK_EQ(p.columns.date_format, std::string("DD-MM-YYYY HH:MM:SS"));
    CHECK_EQ(p.types.size(), 2u);

    // Колонки по имени: банк переставил их местами.
    std::vector<std::string> lines = {"Type;Amount;Date;Desc;Cur;Balance",
                                      "Card Payment;-31;01-08-2026 15:58:01;Card 1111 : CAFE,TOWN,MNE;eur;84.61",
                                      "Card Payment;1.25;02-08-2026 10:00:00;\"GLOVO; refund\";EUR;85.86",
                                      "Exchange;200;03-08-2026 13:02:29;Bought EUR;EUR;285.86",
                                      "Top Up;-7;04-08-2026 09:00:00;Mystery;EUR;278.86",
                                      "Card Payment;-3;31-02-2026 09:00:00;Bad date;EUR;275.86",
                                      ""};
    auto rows = parse_by_columns(p, lines);
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 4u); // 31 февраля — не разобрана
    const auto& r0 = (*rows)[0].candidate;
    CHECK_EQ((*rows)[0].line, 2);
    CHECK_EQ(r0.date, std::string("2026-08-01"));
    CHECK_EQ(r0.amount, std::string("31.00"));
    CHECK_EQ(r0.dir, std::string("expense"));
    CHECK_EQ(r0.currency, std::string("EUR"));
    CHECK_EQ((*rows)[1].candidate.dir, std::string("income")); // плюс у расхода — возврат
    CHECK_EQ((*rows)[1].candidate.description, std::string("GLOVO; refund"));
    CHECK_EQ((*rows)[2].candidate.dir, std::string("transfer"));
    CHECK_EQ((*rows)[3].candidate.dir, std::string("expense")); // тип не из [types] — по знаку

    // Нет колонки из профиля в заголовке — профиль по колонкам не применяется.
    CHECK(!parse_by_columns(p, {"Type;Amount;Date;Description", "x"}).has_value());

    bool threw = false;
    try {
        parse_profile("# version: x\nid: x\nname: X\n[signature]\nx\n[types]\nFee: expense\n");
    } catch (const std::exception&) {
        threw = true; // [types] без колонки type
    }
    CHECK(threw);
}

TEST(profile_examples_numbered_mid_statement) {
    Profile p;
    p.hints = "x";
    p.examples = {{"12.09 KOFE -200,00", {{"date", "2026-09-12"}, {"amount", "200.00"}, {"dir", "expense"},
                                           {"description", "KOFE"}}}};
    auto prompt = profile_prompt(&p, {}, 500);
    CHECK(prompt.find("37| 12.09 KOFE") != std::string::npos);
    CHECK(prompt.find("\"lines\":[37]") != std::string::npos);
    CHECK(prompt.find("1| ") == std::string::npos);
}

TEST(tbank_samples_detect_and_totals) {
    std::string dir = std::string(WALLET_AI_SOURCE_DIR);
    auto profiles = load_profiles(dir + "/prompts/banks");
    const auto* tbank = find_profile(profiles, "tbank");
    REQUIRE(tbank != nullptr);
    for (auto [file, ops] : {std::pair{"statement_rus.txt", 20}, std::pair{"statement_eng.txt", 25}}) {
        std::FILE* f = std::fopen((dir + "/tests/statements/tbank/" + file).c_str(), "rb");
        REQUIRE(f != nullptr);
        std::string raw;
        char buf[4096];
        for (std::size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) raw.append(buf, n);
        std::fclose(f);
        auto lines = split_lines(decode_text(raw));
        // Русская и английская версии — один профиль.
        CHECK(matching_profiles(profiles, lines) == std::vector<std::string>{"tbank"});
        // Строка с суммой — первая строка операции; итоги — стоп-слова профиля.
        CHECK_EQ(money_lines(lines, 1, static_cast<int>(lines.size())), ops + 2);
        CHECK_EQ(uncovered_lines(lines, 1, static_cast<int>(lines.size()), {}, tbank->check.stop_words).size(),
                 static_cast<std::size_t>(ops));
        auto period = find_period(lines);
        CHECK_EQ(period.from, std::string("2026-09-23"));
        CHECK_EQ(period.to, std::string("2026-10-23"));
    }
}

TEST(weavepay_sample_detect_and_dates) {
    std::string dir = std::string(WALLET_AI_SOURCE_DIR);
    auto profiles = load_profiles(dir + "/prompts/banks");
    const auto* weave = find_profile(profiles, "weavepay");
    REQUIRE(weave != nullptr);
    std::FILE* f = std::fopen((dir + "/tests/statements/weavepay/statement.txt").c_str(), "rb");
    REQUIRE(f != nullptr);
    std::string raw;
    char buf[4096];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) raw.append(buf, n);
    std::fclose(f);
    auto lines = split_lines(decode_text(raw));
    CHECK(matching_profiles(profiles, lines) == std::vector<std::string>{"weavepay"});

    // «26 Oct 2026» — английский месяц; цифры даты не становятся суммами.
    auto d = dates_in_line("26 Oct 2026       HPBULICASLOBODE   Pending   € -955.88   € -955.88", weave->check.date_formats);
    REQUIRE(d.size() == 1u);
    CHECK_EQ(to_iso(d[0].y, d[0].m, d[0].d), std::string("2026-10-26"));
    CHECK(dates_in_line("3 September", {"D MON"})[0].m == 9);
    CHECK(dates_in_line("12 сентября 2026", {"D MON"}).empty());
    CHECK(dates_in_line("26 Octopus 2026").empty());
    auto a = amounts_in_line("26 Oct 2026  X  Approved  € 1,000.00  € 1,000.00");
    REQUIRE(!a.empty());
    CHECK_EQ(a[0].cents, 100000LL);
    for (const auto& x : a) CHECK(x.cents != 2600LL && x.cents != 202600LL); // «26», «2026» — дата, не сумма

    // 18 строк таблицы: 16 операций и 2 отклонённых. Строк с суммами 22 — у
    // разорванных операций суммы на своих строках. Отклонённая со статусом и
    // суммами на одной строке — стоп-слово «declined»; у второй суммы ушли на
    // отдельную строку без статуса, её стоп-слово не ловит.
    CHECK_EQ(money_lines(lines, 1, static_cast<int>(lines.size())), 22);
    CHECK_EQ(uncovered_lines(lines, 1, static_cast<int>(lines.size()), {}, weave->check.stop_words).size(), 21u);
}

TEST(profile_clean_and_row_window) {
    const std::string base = "# version: t-1\nid: t\nname: T\n[signature]\nx\n";
    auto p = parse_profile(base + "[check]\nrow_window: 5\n[clean]\ndrop_short_without: €\ndrop_max_chars: 4\n");
    CHECK_EQ(p.check.row_window, 5);
    CHECK_EQ(p.clean.max_chars, 4);
    std::vector<std::string> lines = {"   i s", "off", "  t .", "10 Dec 2026  WWW.VOLI.ME  Approved", "ta te", "KFC €", "7", "итог", "\xC2\xA0o ff"};
    clean_lines(lines, p.clean);
    CHECK(lines == std::vector<std::string>({"", "", "", "10 Dec 2026  WWW.VOLI.ME  Approved", "", "KFC €", "7", "", ""}));

    auto plain = parse_profile(base);
    CHECK_EQ(plain.check.row_window, 0);
    std::vector<std::string> same = {"off", " i s"};
    clean_lines(same, plain.clean);
    CHECK(same == std::vector<std::string>({"off", " i s"}));

    for (const char* bad : {"[clean]\ndrop_max_chars: много\n", "[clean]\ndrop_max_chars: 0\n", "[clean]\ndrop_short_without: €\n",
                            "[clean]\nx: 1\n", "[check]\nrow_window: -1\n", "[check]\nrow_window: 5 строк\n"}) {
        bool threw = false;
        try {
            parse_profile(base + bad);
        } catch (const std::exception&) {
            threw = true;
        }
        CHECK(threw);
    }
}

TEST(numbered_text_without_blanks_keeps_numbers) {
    CHECK_EQ(numbered_text({"a", "", " ", "b"}, 1, 4, true), std::string("1| a\n4| b\n"));
    CHECK_EQ(numbered_text({"a", "", "b"}, 1, 3), std::string("1| a\n2| \n3| b\n"));
}

TEST(verify_rows_window) {
    auto check = [](const std::vector<std::string>& lines, int window, const std::vector<Candidate>& rows) {
        auto ctx = ctx_for(lines, "2026-12-12");
        ctx.wallet_currency = "EUR";
        ctx.rules.date_formats = {"D MON"};
        ctx.rules.row_window = window;
        std::vector<std::string> out;
        for (const auto& v : verify_rows(rows, ctx)) out.push_back(v ? v->check : "нет");
        return out;
    };
    using Checks = std::vector<std::string>;
    auto row = [](std::vector<int> lines, const char* date, const char* amount) {
        return Candidate{std::move(lines), date, amount, "expense", "", "X"};
    };

    // Сумма ниже lines; без окна — как раньше.
    std::vector<std::string> below = {"24 Nov 2026 APOTEKA", "", "", "Approved € -10.11 € -10.11"};
    CHECK(check(below, 5, {row({1}, "2026-11-24", "10.11")}) == Checks({""}));
    CHECK(check(below, 0, {row({1}, "2026-11-24", "10.11")}) == Checks({"amount_not_in_text"}));
    // За окном не ищем.
    CHECK(check({"24 Nov 2026 A", "x", "y", "€ -10.11"}, 2, {row({1}, "2026-11-24", "10.11")}) ==
          Checks({"amount_not_in_text"}));

    // Сумма соседа чужую строку не подтверждает, порядок ответа не важен.
    std::vector<std::string> neighbour = {"24 Nov 2026 A Approved", "25 Nov 2026 B Approved € -10.11"};
    CHECK(check(neighbour, 5, {row({1}, "2026-11-24", "10.11"), row({2}, "2026-11-25", "10.11")}) ==
          Checks({"amount_not_in_text", ""}));
    // Две одинаковые покупки — каждой своя строка.
    std::vector<std::string> twins = {"24 Nov 2026 A", "€ -10.11", "24 Nov 2026 A", "€ -10.11"};
    CHECK(check(twins, 5, {row({1}, "2026-11-24", "10.11"), row({3}, "2026-11-24", "10.11")}) == Checks({"", ""}));
    // Повтор операции моделью не забирает вторую сумму.
    CHECK(check({"24 Nov 2026 A", "€ -10.11"}, 5, {row({1}, "2026-11-24", "10.11"), row({1}, "2026-11-24", "10.11")}) ==
          Checks({"", ""}));

    // Дата между названными строками и выше них.
    std::vector<std::string> inside = {"h i", "30 Nov 2026 VOLI41 Approved", "me", "€ -9.91 € -9.91"};
    CHECK(check(inside, 6, {row({1, 4}, "2026-11-30", "9.91")}) == Checks({""}));
    CHECK(check(inside, 6, {row({4}, "2026-11-30", "9.91")}) == Checks({""}));
    CHECK(check(inside, 6, {row({4}, "2026-11-29", "9.91")}) == Checks({"date_not_in_text"}));
    // Дата выше целой чужой операции — не наша.
    CHECK(check({"30 Nov 2026 A", "29 Nov 2026 B € -1.00", "€ -9.91"}, 6, {row({3}, "2026-11-30", "9.91")}) ==
          Checks({"date_not_in_text"}));

    // Две даты, две суммы: у каждой своя дата, чужая рядом не годится.
    std::vector<std::string> torn = {"07 Dec 2026", "04 Dec 2026", "SHOP19", "SHOP32", "€ -29.17", "€ -13.13", "€ -29.17", "€ -13.13"};
    CHECK(check(torn, 6, {row({3, 5}, "2026-12-07", "29.17"), row({4, 6}, "2026-12-04", "13.13")}) == Checks({"", ""}));
    CHECK(check(torn, 6, {row({3, 5}, "2026-12-04", "29.17"), row({2, 6}, "2026-12-07", "13.13")}) ==
          Checks({"date_not_in_text", "date_not_in_text"}));
    CHECK(check(torn, 6, {row({1, 2, 5}, "2026-12-04", "29.17")}) == Checks({"date_not_in_text"}));
    // Первую операцию модель пропустила — вторая всё равно со второй датой.
    CHECK(check(torn, 6, {row({4, 6}, "2026-12-04", "13.13")}) == Checks({""}));
    CHECK(check(torn, 6, {row({4, 6}, "2026-12-07", "13.13")}) == Checks({"date_not_in_text"}));
}

// lines, даты и суммы — ответ модели на настоящую выписку (импорт 2026-12-12),
// суммы пересчитаны, как в образце. Без окна и очистки 7 строк были с пометками.
TEST(weavepay_torn_rows_verified) {
    std::string dir = std::string(WALLET_AI_SOURCE_DIR);
    auto profiles = load_profiles(dir + "/prompts/banks");
    const auto* weave = find_profile(profiles, "weavepay");
    REQUIRE(weave != nullptr);
    std::FILE* f = std::fopen((dir + "/tests/statements/weavepay/statement_torn.txt").c_str(), "rb");
    REQUIRE(f != nullptr);
    std::string raw;
    char buf[4096];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) raw.append(buf, n);
    std::fclose(f);
    auto lines = split_lines(raw);
    CHECK(matching_profiles(profiles, lines) == std::vector<std::string>{"weavepay"});
    auto total = lines.size();
    clean_lines(lines, weave->clean);
    CHECK_EQ(lines.size(), total);

    std::vector<Candidate> rows;
    auto add = [&](std::vector<int> ns, const char* date, const char* amount, const char* dir_ = "expense") {
        rows.push_back({std::move(ns), date, amount, dir_, "", "X"});
    };
    add({67, 70}, "2026-12-10", "42.73");
    add({78, 80}, "2026-12-10", "2.77");
    add({80, 83}, "2026-12-09", "109.50");
    add({85, 89}, "2026-12-09", "39.60");
    add({89, 96}, "2026-12-09", "25.04");
    add({102, 105}, "2026-12-07", "5.06");
    add({110, 113}, "2026-12-07", "21.29");
    add({123, 126}, "2026-12-04", "29.20");
    add({129, 132}, "2026-12-03", "7.96");
    add({135, 138}, "2026-12-02", "1.36");
    add({142, 145}, "2026-12-02", "11.78");
    add({151, 157}, "2026-11-30", "7.23");
    add({163, 166}, "2026-11-29", "74.09");
    add({169, 172}, "2026-11-25", "4.21");
    add({175}, "2026-11-25", "73.78");
    add({177}, "2026-11-24", "7.38");
    add({187}, "2026-11-21", "8.25");
    add({189}, "2026-11-12", "11.88");
    add({199}, "2026-11-11", "61.33");
    add({204}, "2026-11-11", "15.80");
    add({208}, "2026-11-05", "5.66");
    add({214}, "2026-11-04", "657.00", "transfer");
    add({220}, "2026-11-04", "42.22");
    auto ctx = ctx_for(lines, "2026-12-12");
    ctx.wallet_currency = "EUR";
    ctx.period = find_period(lines);
    ctx.rules = weave->check;
    std::set<int> covered;
    for (const auto& v : verify_rows(rows, ctx)) {
        REQUIRE(v.has_value());
        CHECK_EQ(v->check, std::string(""));
        covered.insert(v->lines.begin(), v->lines.end());
    }
    // 13,13 (здесь 9,58) модель тогда не вернула — видна в «не разобрано».
    // Остальное — вторая колонка сумм на своей строке у порванных операций.
    CHECK(uncovered_lines(lines, 1, static_cast<int>(lines.size()), covered, ctx.rules.stop_words) ==
          std::vector<int>({72, 115, 116, 118, 146}));

    // 07 Dec вместо 04 Dec — ошибка модели, которую должна поймать проверка.
    rows.push_back({{106, 115}, "2026-12-07", "9.58", "expense", "", "TEAMEDICA32"});
    CHECK_EQ(verify_rows(rows, ctx).back()->check, std::string("date_not_in_text"));
    rows.back().date = "2026-12-04";
    CHECK_EQ(verify_rows(rows, ctx).back()->check, std::string(""));
}

TEST(wirex_sample_by_columns) {
    std::string dir = std::string(WALLET_AI_SOURCE_DIR);
    auto profiles = load_profiles(dir + "/prompts/banks");
    const auto* wirex = find_profile(profiles, "wirex");
    REQUIRE(wirex != nullptr);
    std::FILE* f = std::fopen((dir + "/tests/statements/wirex/statement_eur.csv").c_str(), "rb");
    REQUIRE(f != nullptr);
    std::string raw;
    char buf[4096];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) raw.append(buf, n);
    std::fclose(f);

    auto lines = split_lines(decode_text(raw)); // UTF-16LE без BOM, как у банка
    CHECK(matching_profiles(profiles, lines) == std::vector<std::string>{"wirex"});
    auto rows = parse_by_columns(*wirex, lines);
    REQUIRE(rows.has_value());
    CHECK_EQ(rows->size(), 106u);

    auto ctx = ctx_for(lines, "2026-10-23");
    ctx.wallet_currency = "EUR";
    ctx.period = find_period(lines);
    ctx.rules = wirex->check;
    std::set<int> covered;
    int transfers = 0;
    int refunds = 0;
    for (const auto& r : *rows) {
        auto v = verify_row(r.candidate, ctx);
        REQUIRE(v.has_value());
        CHECK_EQ(v->check, std::string(""));
        covered.insert(v->lines.begin(), v->lines.end());
        transfers += v->dir == "transfer" ? 1 : 0;
        refunds += v->dir == "income" ? 1 : 0;
    }
    CHECK_EQ(transfers, 24 + 2 + 3 + 2); // Exchange, Bank Transfer, ATM Withdrawal, Money Sent
    CHECK_EQ(refunds, 1);                // возврат по карте (Glovo)
    CHECK(uncovered_lines(lines, 1, static_cast<int>(lines.size()), covered, ctx.rules.stop_words).empty());
}

TEST(source_files) {
    CHECK_EQ(extract_file("statement.xlsx", b64("x"), 100).error, std::string("unsupported_file"));
    CHECK_EQ(extract_file("big.csv", b64(std::string(200, 'a')), 100).error, std::string("too_large"));
    CHECK_EQ(extract_file("a.csv", "!!!", 100).error, std::string("bad_base64"));
    auto csv = extract_file("s.csv", b64("\xC4\xE0\xF2\xE0;\xD1\xF3\xEC\xEC\xE0\n"), 1000);
    CHECK(csv.error.empty());
    CHECK(csv.csv);
    CHECK_EQ(csv.text, std::string("Дата;Сумма\n"));
    CHECK_EQ(*decode_base64("0J/RgNC40LLQtdGC"), std::vector<unsigned char>({0xD0, 0x9F, 0xD1, 0x80, 0xD0, 0xB8,
                                                                           0xD0, 0xB2, 0xD0, 0xB5, 0xD1, 0x82}));

    auto pdf = extract_file("s.pdf", b64(tiny_pdf("12.09 KOFE 200,00")), 100000);
    CHECK(pdf.error.empty());
    CHECK(pdf.text.find("KOFE 200,00") != std::string::npos);
    CHECK_EQ(extract_file("scan.pdf", b64(tiny_pdf("")), 100000).error, std::string("no_text"));

    // #39: жёсткий потолок на вывод — pdftotext с крошечным max_output_bytes
    // убивается, nullopt (битый/злонамеренный PDF не раздувает память);
    // тот же PDF с нормальным лимитом извлекается (минимальное окружение и
    // закрытые дескрипторы не мешают запуску).
    CHECK(!pdf_to_text(tiny_pdf("12.09 KOFE 200,00"), 20, 256u * 1024 * 1024, 4).has_value());
    CHECK(pdf_to_text(tiny_pdf("12.09 KOFE 200,00"), 20, 256u * 1024 * 1024, 1024).has_value());
}

namespace {

std::string completion(const std::string& content, const std::string& finish = "stop") {
    return nlohmann::json{{"choices", {{{"finish_reason", finish}, {"message", {{"content", content}}}}}},
                          {"usage", {{"completion_tokens", 42}}}}
        .dump();
}

llm::Prompt real(const char* file) {
    return llm::load_prompt(std::string(WALLET_AI_SOURCE_DIR) + "/prompts/" + file);
}

} // namespace

TEST(rows_request_and_response) {
    llm::RowsRequest r;
    r.numbered_text = "17| 12.09 YANDEX*GO MOSCOW -450,00\n";
    r.date_context = "12.09.2026";
    r.today = "2026-10-22";
    r.wallet_currency = "RUB";
    r.profile = "Особенности: последняя колонка — остаток.";
    llm::CallOptions opts;
    opts.max_tokens = llm::rows_max_tokens(1, r.numbered_text.size(), 8000);
    auto body = llm::rows_request_body(r, real("extract_rows.txt"), "wallet-parse", opts);
    const auto& msgs = body["messages"];
    CHECK_EQ(msgs.size(), 2u);
    auto system = msgs[0]["content"].get<std::string>();
    CHECK(system.find("{") == std::string::npos); // все подстановки заменены
    CHECK(system.find("остаток") != std::string::npos);
    CHECK(system.find("не указан") != std::string::npos);
    CHECK(msgs[1]["content"].get<std::string>().find("17| 12.09 YANDEX*GO") != std::string::npos);
    CHECK(msgs[1]["content"].get<std::string>().find("12.09.2026") != std::string::npos);
    CHECK(body["response_format"]["json_schema"]["strict"].get<bool>());
    CHECK_EQ(body["max_tokens"].get<int>(), 305);
    CHECK_EQ(body["reasoning_effort"].get<std::string>(), std::string("none"));

    auto ok = llm::parse_rows_response(200, completion(R"({"rows":[{"lines":[17],"date":"2026-09-12",
        "amount":"450.00","dir":"expense","currency":"","description":"YANDEX*GO MOSCOW"}]})"));
    REQUIRE(ok.status == llm::Status::Ok);
    REQUIRE(ok.rows.size() == 1u);
    CHECK_EQ(ok.rows[0].lines[0], 17);
    CHECK_EQ(ok.rows[0].amount, std::string("450.00"));
    CHECK_EQ(ok.completion_tokens, 42);
    CHECK_EQ(llm::parse_rows_response(200, completion("{\"rows\":[{\"lin", "length")).detail,
             std::string("finish_reason_length"));
    CHECK(llm::parse_rows_response(200, completion(R"({"rows":[{"lines":[1]}]})")).status ==
          llm::Status::BadResponse);
    CHECK(llm::parse_rows_response(503, "").status == llm::Status::Unavailable);

    // Промпт с профилем и фрагментом укладывается в контекст 4096 вместе с ответом.
    llm::RowsRequest big = r;
    big.profile = std::string(500 * 3, 'x');
    big.numbered_text = std::string(1800 - 500 * 3, '1');
    auto big_body = llm::rows_request_body(big, real("extract_rows.txt"), "m", opts);
    std::size_t prompt_tokens = estimate_tokens(big_body["messages"][0]["content"].get<std::string>()) +
                                estimate_tokens(big_body["messages"][1]["content"].get<std::string>());
    int room = llm::rows_answer_room(4096, 500, estimate_tokens(big.numbered_text));
    CHECK(prompt_tokens + static_cast<std::size_t>(llm::rows_max_tokens(30, 1800, room)) <= 4096u);
}

TEST(classify_request_and_response) {
    llm::ClassifyRequest r{{"YANDEX*GO", "APTEKA 36.6"}, {"Такси", "Здоровье"}};
    auto body = llm::classify_request_body(r, real("classify_rows.txt"), "m", llm::CallOptions{});
    auto schema = body["response_format"]["json_schema"]["schema"];
    CHECK_EQ(schema["properties"]["items"]["items"]["properties"]["category"]["enum"],
             (nlohmann::json{"Такси", "Здоровье", ""}));
    auto user = body["messages"][1]["content"].get<std::string>();
    CHECK_EQ(user, std::string("0| YANDEX*GO\n1| APTEKA 36.6\n"));
    // В модель не уходят суммы и даты — только pattern.
    CHECK(body.dump().find("450") == std::string::npos);
    auto ok = llm::parse_classify_response(200, completion(R"({"items":[{"i":0,"category":"Такси","confidence":0.9}]})"));
    REQUIRE(ok.status == llm::Status::Ok);
    CHECK_EQ(ok.items[0].category, std::string("Такси"));
    CHECK(llm::parse_classify_response(200, completion(R"({"items":[{"i":"0"}]})")).status == llm::Status::BadResponse);
}
