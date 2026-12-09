#include "debts.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>

#include "callback.hpp"
#include "card.hpp"

using nlohmann::json;

namespace debts {

namespace {

// Деньги считаем целыми в масштабе 10^8 (больше знаков после точки у сумм
// бота не бывает: parse_amount режет на 8).
constexpr int kScale = 8;
constexpr std::int64_t kScaleFactor = 100000000; // 10^kScale

// Тип для сумм в масштабе 10^8. Где есть __int128 (x86-64, arm64) — он: целая часть
// до 2^100. На 32-битных платформах (ARMv6/ARMv7, например контур на Raspberry Pi 1 B)
// __int128 нет — запасной int64_t: целая часть до ~9,2·10^10, что с запасом покрывает
// суммы бота; больше — «не число», как и сверх 2^100 на 128-битном пути.
// WALLET_TELEGRAM_NO_INT128 включает запасной путь принудительно (проверка тестами на x86).
#if defined(__SIZEOF_INT128__) && !defined(WALLET_TELEGRAM_NO_INT128)
using Wide = __int128;
constexpr Wide kWholeMax = static_cast<Wide>(1) << 100;
#else
using Wide = std::int64_t;
constexpr Wide kWholeMax = INT64_MAX / kScaleFactor - 1;
#endif
// Предел модуля значения после parse_dec (целая часть * 10^8 + дробная): результат
// сложения/вычитания за него не выпускаем — format_dec не должен получить значение,
// у которого -v переполняется.
constexpr Wide kAbsMax = kWholeMax * kScaleFactor;

std::string str(const json& obj, const char* key) {
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

bool flag(const json& obj, const char* key) {
    auto it = obj.find(key);
    return it != obj.end() && it->is_boolean() && it->get<bool>();
}

int precision_of(const std::string& s) {
    if (s.empty()) return 2;
    try {
        return std::clamp(std::stoi(s), 0, kScale);
    } catch (...) {
        return 2;
    }
}

std::string trim(const std::string& s) {
    auto not_space = [](unsigned char c) { return std::isspace(c) == 0; };
    auto begin = std::find_if(s.begin(), s.end(), not_space);
    auto end = std::find_if(s.rbegin(), s.rend(), not_space).base();
    return begin < end ? std::string(begin, end) : std::string{};
}

// "-12.50" -> -1250000000. false — не число.
bool parse_dec(const std::string& s, Wide& out) {
    std::size_t i = 0;
    bool neg = false;
    if (i < s.size() && (s[i] == '-' || s[i] == '+')) neg = s[i++] == '-';
    if (i >= s.size()) return false;
    Wide whole = 0;
    bool any = false;
    for (; i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) != 0; ++i) {
        whole = whole * 10 + (s[i] - '0');
        any = true;
        if (whole > kWholeMax) return false;
    }
    Wide frac = 0;
    int digits = 0;
    if (i < s.size() && s[i] == '.') {
        ++i;
        for (; i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) != 0; ++i) {
            any = true;
            if (digits < kScale) {
                frac = frac * 10 + (s[i] - '0');
                ++digits;
            }
        }
    }
    if (!any || i != s.size()) return false;
    for (; digits < kScale; ++digits) frac *= 10;
    Wide scale = 1;
    for (int k = 0; k < kScale; ++k) scale *= 10;
    Wide v = whole * scale + frac;
    out = neg ? -v : v;
    return true;
}

// Масштаб 10^8 -> "-12.50" с precision знаками (округление от нуля: числа
// приходят уже в точности валюты, округлять приходится только мусор).
std::string format_dec(Wide v, int precision) {
    bool neg = v < 0;
    if (neg) v = -v;
    precision = std::clamp(precision, 0, kScale);
    Wide unit = 1;
    for (int k = 0; k < kScale - precision; ++k) unit *= 10;
    Wide rounded = (v + unit / 2) / unit; // в единицах 10^-precision
    Wide pow = 1;
    for (int k = 0; k < precision; ++k) pow *= 10;
    Wide whole = rounded / pow;
    Wide frac = rounded % pow;

    auto to_s = [](Wide x) {
        if (x == 0) return std::string("0");
        std::string out;
        while (x > 0) {
            out.insert(out.begin(), static_cast<char>('0' + static_cast<int>(x % 10)));
            x /= 10;
        }
        return out;
    };
    std::string out = to_s(whole);
    if (precision > 0) {
        std::string f = to_s(frac);
        out += "." + std::string(static_cast<std::size_t>(precision) - f.size(), '0') + f;
    }
    if (neg && rounded != 0) out.insert(out.begin(), '-');
    return out;
}

// "2026-12-31" -> "31.12.2026"; не дата — как есть.
std::string format_due(const std::string& iso) {
    if (iso.size() < 10 || iso[4] != '-' || iso[7] != '-') return iso;
    return iso.substr(8, 2) + "." + iso.substr(5, 2) + "." + iso.substr(0, 4);
}

std::string money(const std::string& amount, int precision, const std::string& symbol) {
    return text::format_amount(amount.empty() ? "0" : amount, std::to_string(precision), symbol);
}

std::string direction_text(int sign) {
    if (sign > 0) return "мне должны";
    if (sign < 0) return "я должен";
    return "долг закрыт";
}

bool starts_amount(const std::string& tok) {
    if (tok.empty()) return false;
    unsigned char c = static_cast<unsigned char>(tok[0]);
    if (std::isdigit(c) != 0 || tok[0] == '$') return true;
    return tok.compare(0, 3, "\xE2\x82\xAC") == 0    // €
           || tok.compare(0, 3, "\xE2\x82\xBD") == 0; // ₽
}

std::string wallet_button_text(const resolver::Wallet& w) {
    std::string cur = w.symbol.empty() ? w.iso_code : w.symbol;
    return cur.empty() ? w.name : w.name + " · " + cur;
}

// Количество знаков для суммы в карточке: у выбранного займа — его точность,
// иначе сколько ввёл пользователь.
std::string amount_text(const Data& d) {
    const Loan* loan = chosen_loan(d);
    if (loan != nullptr) return money(d.expense.amount, loan->precision, loan->symbol);
    return text::format_amount(d.expense.amount, std::to_string(d.expense.fraction_digits), d.expense.currency_hint);
}

template <typename T>
std::optional<std::size_t> index_by_uuid(const std::vector<T>& items, const std::string& uuid) {
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (items[i].uuid == uuid) return i;
    }
    return std::nullopt;
}

} // namespace

// --- Справочник и отчёт -----------------------------------------------------

std::vector<AccountRef> parse_debt_accounts(const json& body) {
    std::vector<AccountRef> out;
    auto it = body.find("accounts");
    if (it == body.end() || !it->is_array()) return out;
    for (const auto& a : *it) {
        if (str(a, "kind") != "wallet") continue;
        auto cp = a.find("counterparty_uuid");
        if (cp == a.end() || !cp->is_string() || cp->get<std::string>().empty()) continue;
        std::string uuid = str(a, "uuid");
        if (uuid.empty()) continue;
        AccountRef r;
        r.uuid = uuid;
        r.name = str(a, "name");
        r.iso_code = str(a, "iso_code");
        r.symbol = str(a, "symbol");
        r.precision = precision_of(str(a, "precision"));
        r.archived = flag(a, "is_archived");
        r.counterparty_uuid = cp->get<std::string>();
        out.push_back(std::move(r));
    }
    return out;
}

std::optional<Report> parse_report(const json& body) {
    auto cps = body.find("counterparties");
    if (!body.is_object() || cps == body.end() || !cps->is_array()) return std::nullopt;
    Report out;
    out.receivable_eq = str(body, "receivable_eq");
    out.payable_eq = str(body, "payable_eq");
    out.incomplete = flag(body, "incomplete");
    for (const auto& c : *cps) {
        Counterparty cp;
        cp.uuid = str(c, "counterparty_uuid");
        cp.name = str(c, "name");
        auto rows = c.find("accounts");
        if (rows != c.end() && rows->is_array()) {
            for (const auto& r : *rows) {
                Row row;
                row.account_uuid = str(r, "account_uuid");
                row.name = str(r, "account_name");
                row.symbol = str(r, "symbol");
                row.precision = precision_of(str(r, "precision"));
                row.archived = flag(r, "is_archived");
                row.due_date = str(r, "due_date");
                row.balance = str(r, "balance_to");
                cp.rows.push_back(std::move(row));
            }
        }
        out.counterparties.push_back(std::move(cp));
    }
    return out;
}

int sign_of(const std::string& decimal) {
    Wide v = 0;
    if (!parse_dec(decimal, v)) return 0;
    return v > 0 ? 1 : (v < 0 ? -1 : 0);
}

std::string abs_decimal(const std::string& decimal) {
    if (!decimal.empty() && (decimal[0] == '-' || decimal[0] == '+')) return decimal.substr(1);
    return decimal;
}

std::string apply_delta(const std::string& balance, const std::string& amount, bool to_debt, int precision) {
    Wide b = 0;
    Wide a = 0;
    if (!parse_dec(balance.empty() ? "0" : balance, b) || !parse_dec(amount, a)) return balance;
    Wide r = 0;
    bool overflow = to_debt ? __builtin_add_overflow(b, a, &r) : __builtin_sub_overflow(b, a, &r);
    if (overflow || r > kAbsMax || r < -kAbsMax) return balance; // как и при нечисле: баланс не меняем
    return format_dec(r, precision);
}

bool row_visible(const Row& row) { return sign_of(row.balance) != 0; }

bool any_visible(const Report& report) {
    for (const auto& c : report.counterparties) {
        if (std::any_of(c.rows.begin(), c.rows.end(), row_visible)) return true;
    }
    return false;
}

std::string format_row(const Row& row) {
    int sign = sign_of(row.balance);
    std::string out = row.name + ": " + money(abs_decimal(row.balance), row.precision, row.symbol) + " — " +
                      direction_text(sign);
    if (!row.due_date.empty()) out += ", до " + format_due(row.due_date);
    return out;
}

std::string render_counterparty(const Counterparty& c) {
    std::string out;
    for (const auto& row : c.rows) {
        if (row_visible(row)) out += "• " + format_row(row) + "\n";
    }
    if (out.empty()) return "У «" + c.name + "» долгов нет.";
    return c.name + "\n" + out;
}

std::string totals_line(const Report& report, const Eq& eq) {
    std::string out = "Мне должны: " + money(report.receivable_eq, eq.precision, eq.symbol) +
                      " · Я должен: " + money(report.payable_eq, eq.precision, eq.symbol);
    if (report.incomplete) out += " (без учёта кошельков без курса)";
    return out;
}

std::string render_list(const Report& report, const Eq& eq) {
    if (!any_visible(report)) return "Долгов нет.";
    std::string out = "Долги:\n\n";
    for (const auto& c : report.counterparties) {
        if (!std::any_of(c.rows.begin(), c.rows.end(), row_visible)) continue;
        out += render_counterparty(c) + "\n";
    }
    out += totals_line(report, eq);
    return out;
}

std::string wallets_line(const Report& report, const Eq& eq) {
    if (!any_visible(report)) return {};
    return "Долги: мне должны " + money(report.receivable_eq, eq.precision, eq.symbol) + " · я должен " +
           money(report.payable_eq, eq.precision, eq.symbol) + " — /debts";
}

text::Match match_counterparty(const std::string& query, const Report& report) {
    std::vector<text::Named> items;
    for (const auto& c : report.counterparties) {
        if (!c.rows.empty()) items.push_back({c.uuid, c.name});
    }
    return text::resolve_name(query, items);
}

std::vector<std::string> names_with_debts(const Report& report) {
    std::vector<std::string> out;
    for (const auto& c : report.counterparties) {
        if (std::any_of(c.rows.begin(), c.rows.end(), row_visible)) out.push_back(c.name);
    }
    return out;
}

// --- Команды ----------------------------------------------------------------

const char* command_name(Kind kind) {
    switch (kind) {
    case Kind::Lend: return "lend";
    case Kind::Borrow: return "borrow";
    case Kind::Repay: return "repay";
    }
    return "lend";
}

std::string usage(Kind kind) {
    std::string who = kind == Kind::Lend ? "кому" : (kind == Kind::Borrow ? "у кого" : "кто");
    return std::string("Использование: /") + command_name(kind) + " <" + who +
           "> <сумма> [валюта] [@кошелёк] [дата] [// комментарий]";
}

namespace {

struct Tok {
    std::size_t start;
    std::size_t len;
};

std::vector<Tok> tokens_of(const std::string& s) {
    std::vector<Tok> toks;
    for (std::size_t i = 0; i < s.size();) {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) != 0) ++i;
        if (i >= s.size()) break;
        std::size_t j = i;
        while (j < s.size() && std::isspace(static_cast<unsigned char>(s[j])) == 0) ++j;
        toks.push_back({i, j - i});
        i = j;
    }
    return toks;
}

} // namespace

bool has_amount_candidate(const std::string& args) {
    std::string s = trim(args);
    std::vector<Tok> toks = tokens_of(s);
    for (std::size_t k = 1; k < toks.size(); ++k) {
        std::string tok = s.substr(toks[k].start, toks[k].len);
        if (tok.compare(0, 2, "//") == 0) return false;
        if (starts_amount(tok)) return true;
    }
    return false;
}

Parsed parse_command(const std::string& args, const parser::Names& names, const parser::Now& now) {
    Parsed out;
    std::string s = trim(args);
    std::vector<Tok> toks = tokens_of(s);

    std::optional<parser::ParseError::Reason> first_error;
    // Контрагент — минимум одно слово, поэтому сумму ищем со второго.
    for (std::size_t k = 1; k < toks.size(); ++k) {
        std::string tok = s.substr(toks[k].start, toks[k].len);
        if (tok.compare(0, 2, "//") == 0) break; // после «//» — комментарий, сумм там не ищем
        if (!starts_amount(tok)) continue;
        parser::Result r = parser::parse_strict(s.substr(toks[k].start), names, now);
        if (!r.ok) {
            using Reason = parser::ParseError::Reason;
            // Сумма разобрана, а дата неверна или сумма нулевая — это ответ
            // пользователю, а не повод искать сумму дальше («Вася 100 31.02»:
            // следующее слово само похоже на сумму).
            if (r.error.reason == Reason::BadDate || r.error.reason == Reason::FutureDate ||
                r.error.reason == Reason::ZeroAmount) {
                out.status = Parsed::Status::Error;
                out.reason = r.error.reason;
                return out;
            }
            // «5б», «1,200.50»: возможно, это часть имени — ищем дальше.
            if (r.error.reason != Reason::NoAmount && !first_error) first_error = r.error.reason;
            continue;
        }
        // Категории у долга нет: лишние слова — не наш формат («Иван 2 5000»
        // на «2» даст категорию «5000» — берём следующую сумму).
        if (!r.expense.category.empty()) continue;
        out.status = Parsed::Status::Ok;
        out.counterparty = trim(s.substr(0, toks[k].start));
        out.expense = r.expense;
        return out;
    }
    if (first_error) {
        out.status = Parsed::Status::Error;
        out.reason = *first_error;
        return out;
    }
    out.status = Parsed::Status::Usage;
    return out;
}

// --- Черновик ---------------------------------------------------------------

std::vector<Loan> loans_of(const Report& report, const std::string& counterparty_uuid,
                           const std::vector<AccountRef>& refs) {
    std::vector<Loan> out;
    for (const auto& c : report.counterparties) {
        if (c.uuid != counterparty_uuid) continue;
        for (const auto& row : c.rows) {
            if (row.archived) continue;
            auto ref = std::find_if(refs.begin(), refs.end(),
                                    [&](const AccountRef& r) { return r.uuid == row.account_uuid; });
            if (ref == refs.end() || ref->archived || ref->iso_code.empty()) continue;
            Loan l;
            l.uuid = row.account_uuid;
            l.name = row.name;
            l.iso_code = ref->iso_code;
            l.symbol = row.symbol.empty() ? ref->symbol : row.symbol;
            l.precision = row.precision;
            l.balance = row.balance;
            l.due_date = row.due_date;
            out.push_back(std::move(l));
        }
    }
    return out;
}

void pick_wallet(Data& d, const std::string& default_wallet_uuid) {
    d.wallet.reset();
    d.wallet_why = Data::WalletWhy::None;
    if (!d.expense.wallet.empty()) {
        std::vector<text::Named> items;
        for (const auto& w : d.wallets) items.push_back({w.uuid, w.name});
        text::Match m = text::resolve_name(d.expense.wallet, items);
        switch (m.kind) {
        case text::Match::Kind::Found:
            d.wallet = index_by_uuid(d.wallets, m.found.uuid);
            break;
        case text::Match::Kind::Ambiguous:
            d.wallet_why = Data::WalletWhy::Ambiguous;
            break;
        case text::Match::Kind::NotFound:
            d.wallet_why = Data::WalletWhy::NotFound;
            break;
        }
        return;
    }
    if (!default_wallet_uuid.empty()) d.wallet = index_by_uuid(d.wallets, default_wallet_uuid);
    if (!d.wallet) d.wallet_why = Data::WalletWhy::NotGiven;
}

Advance advance(Data& d, std::string* need_iso) {
    auto need = [&](const std::string& iso) {
        if (need_iso != nullptr) *need_iso = iso;
    };
    if (d.wallets.empty()) return Advance::NoWallets;

    if (!d.loan) {
        std::string iso = d.expense.currency_hint;
        if (iso.empty() && d.wallet) iso = d.wallets[*d.wallet].iso_code;
        d.loan_candidates.clear();
        for (std::size_t i = 0; i < d.loans.size(); ++i) {
            if (iso.empty() || d.loans[i].iso_code == iso) d.loan_candidates.push_back(i);
        }
        // Валюта не названа, а у контрагента займы только в других валютах:
        // берём их — кошелёк потом попросим в валюте займа.
        if (d.loan_candidates.empty() && d.expense.currency_hint.empty()) {
            for (std::size_t i = 0; i < d.loans.size(); ++i) d.loan_candidates.push_back(i);
        }
        if (d.loan_candidates.empty()) {
            need(iso);
            return Advance::NoLoan;
        }
        if (d.loan_candidates.size() == 1) {
            d.loan = d.loan_candidates[0];
        } else {
            d.step = Data::Step::Loan;
            return Advance::Ready;
        }
    }

    const Loan& loan = d.loans[*d.loan];
    if (d.kind == Kind::Repay && sign_of(loan.balance) == 0) return Advance::NothingToRepay;
    d.repay_sign = sign_of(loan.balance);

    // Перевод между кошельками разных валют молча не пишем: просим кошелёк в
    // валюте займа.
    if (d.wallet && d.wallets[*d.wallet].iso_code != loan.iso_code) {
        d.wallet_mismatch_name = d.wallets[*d.wallet].name;
        d.wallet.reset();
        d.wallet_why = Data::WalletWhy::CurrencyMismatch;
    }
    if (!d.wallet) {
        d.wallet_candidates.clear();
        for (std::size_t i = 0; i < d.wallets.size(); ++i) {
            if (d.wallets[i].iso_code == loan.iso_code) d.wallet_candidates.push_back(i);
        }
        if (d.wallet_candidates.empty()) {
            need(loan.iso_code);
            return Advance::NoWalletInCurrency;
        }
        // Кошелёк не назван и не выбран по умолчанию, а в валюте займа он один —
        // берём его, как resolver у траты («по валюте»).
        if (d.wallet_why == Data::WalletWhy::NotGiven && d.wallet_candidates.size() == 1) {
            d.wallet = d.wallet_candidates[0];
            d.wallet_why = Data::WalletWhy::None;
        } else {
            d.step = Data::Step::Wallet;
            return Advance::Ready;
        }
    }
    if (!resolver::fits_precision(d.expense, d.wallets[*d.wallet])) return Advance::Precision;
    d.step = Data::Step::Card;
    return Advance::Ready;
}

void ask_wallet(Data& d) {
    d.wallet_why = Data::WalletWhy::None;
    d.wallet_candidates.clear();
    for (std::size_t i = 0; i < d.wallets.size(); ++i) {
        if (d.loan && d.wallets[i].iso_code != d.loans[*d.loan].iso_code) continue;
        d.wallet_candidates.push_back(i);
    }
    d.step = Data::Step::Wallet;
}

bool to_debt(const Data& d) {
    switch (d.kind) {
    case Kind::Lend: return true;
    case Kind::Borrow: return false;
    case Kind::Repay: return d.repay_sign < 0;
    }
    return true;
}

const Loan* chosen_loan(const Data& d) { return d.loan ? &d.loans[*d.loan] : nullptr; }

const resolver::Wallet* chosen_wallet(const Data& d) { return d.wallet ? &d.wallets[*d.wallet] : nullptr; }

std::string verb(const Data& d, bool lower) {
    std::string v;
    switch (d.kind) {
    case Kind::Lend: v = lower ? "дал" : "Дал"; break;
    case Kind::Borrow: v = lower ? "взял" : "Взял"; break;
    case Kind::Repay:
        if (d.repay_sign > 0) v = lower ? "вернули" : "Вернули";
        else v = lower ? "вернул" : "Вернул";
        break;
    }
    return v;
}

std::string balance_text(const Loan& loan, const std::string& balance) {
    return money(abs_decimal(balance), loan.precision, loan.symbol) + " — " + direction_text(sign_of(balance));
}

std::string summary(const Data& d, const std::string& today, const std::string& yesterday) {
    const Loan* loan = chosen_loan(d);
    const resolver::Wallet* w = chosen_wallet(d);
    std::string out = verb(d, false) + ": " + (loan != nullptr ? loan->name : d.counterparty_name) + ", " +
                      amount_text(d);
    if (w != nullptr) {
        bool known = loan != nullptr || d.kind != Kind::Repay;
        std::string prep = !known ? "кошелёк" : (to_debt(d) ? "из" : "на");
        out += ", " + prep + " «" + w->name + "»";
    }
    out += ", " + card::format_date(d.expense.datetime, today, yesterday);
    if (!d.expense.comment.empty()) out += " — " + text::truncate_utf8(d.expense.comment, 80);
    return out;
}

namespace {

telegram::Button cancel_button(const std::string& id) {
    return {"✕ Не записывать", callback::make_debt(id, callback::DebtKind::Cancel)};
}

void add_pairs(telegram::Keyboard& kb, const std::vector<telegram::Button>& buttons) {
    for (std::size_t i = 0; i < buttons.size(); i += 2) {
        std::vector<telegram::Button> row{buttons[i]};
        if (i + 1 < buttons.size()) row.push_back(buttons[i + 1]);
        kb.push_back(std::move(row));
    }
}

void render_loan(const Data& d, const std::string& id, Message& m) {
    m.text += "Какой заём у «" + d.counterparty_name + "»?";
    for (std::size_t i : d.loan_candidates) {
        const Loan& l = d.loans[i];
        std::string label = l.name + " (" + money(abs_decimal(l.balance), l.precision, l.symbol);
        if (!l.due_date.empty()) label += ", до " + format_due(l.due_date);
        label += ")";
        m.keyboard.push_back({{label, callback::make_debt(id, callback::DebtKind::PickLoan, static_cast<int>(i))}});
    }
    m.keyboard.push_back({cancel_button(id)});
}

void render_wallet(const Data& d, const std::string& id, Message& m) {
    const Loan* loan = chosen_loan(d);
    std::string iso = loan != nullptr ? loan->iso_code : d.expense.currency_hint;
    switch (d.wallet_why) {
    case Data::WalletWhy::NotFound:
        m.text += "Нет кошелька «" + d.expense.wallet + "». Какой?";
        break;
    case Data::WalletWhy::Ambiguous:
        m.text += "Кошелёк «" + d.expense.wallet + "» — какой именно?";
        break;
    case Data::WalletWhy::CurrencyMismatch:
        m.text += "Заём «" + (loan != nullptr ? loan->name : d.counterparty_name) + "» — в " + iso + ", а кошелёк «" +
                  d.wallet_mismatch_name + "» — в другой валюте. Конвертации нет — выберите кошелёк в " + iso + ":";
        break;
    default:
        m.text += "Какой кошелёк?";
        break;
    }
    std::vector<telegram::Button> buttons;
    for (std::size_t i : d.wallet_candidates) {
        buttons.push_back({wallet_button_text(d.wallets[i]),
                           callback::make_debt(id, callback::DebtKind::PickWallet, static_cast<int>(i))});
    }
    add_pairs(m.keyboard, buttons);
    m.keyboard.push_back({cancel_button(id)});
}

void render_card(const Data& d, const std::string& id, Message& m) {
    if (d.attempted) {
        m.text += "Не удалось связаться с сервером — возможно, операция уже записана. Нажмите, чтобы проверить.";
        m.keyboard.push_back({{"✓ Проверить ещё раз", callback::make_debt(id, callback::DebtKind::Save)}});
        return;
    }
    m.text += "Записать?";
    m.keyboard.push_back({{"✓ Записать", callback::make_debt(id, callback::DebtKind::Save)}});
    m.keyboard.push_back({{"Кошелёк…", callback::make_debt(id, callback::DebtKind::EditWallet)}});
    m.keyboard.push_back({cancel_button(id)});
}

} // namespace

Message render(const Data& d, const std::string& draft_id, const std::string& today, const std::string& yesterday) {
    Message m;
    if (d.step == Data::Step::Done) {
        const Loan* loan = chosen_loan(d);
        m.text = "✓ Записано: " + verb(d, true) + " " + (loan != nullptr ? loan->name : d.counterparty_name) + " " +
                 amount_text(d) + ".";
        if (!d.done_text.empty()) m.text += " " + d.done_text;
        return m;
    }
    m.text = "Понял так: " + summary(d, today, yesterday) + "\n\n";
    switch (d.step) {
    case Data::Step::Loan:
        render_loan(d, draft_id, m);
        break;
    case Data::Step::Wallet:
        render_wallet(d, draft_id, m);
        break;
    case Data::Step::Card:
        render_card(d, draft_id, m);
        break;
    case Data::Step::Done:
        break;
    }
    return m;
}

} // namespace debts
