#ifdef WITH_POSTGRESQL

#include "PGHTTP.hpp"

#include "apostol/http.hpp"
#include "apostol/http_utils.hpp"
#include "apostol/pg.hpp"
#include "apostol/pg_exec.hpp"
#include "apostol/pg_utils.hpp"

#include <algorithm>
#include <cstddef>
#include <fmt/format.h>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

namespace apostol
{

// ─── Construction ───────────────────────────────────────────────────────────

PGHTTP::PGHTTP(Application& app)
    : pool_(app.db_pool())
    , enabled_(true)
{
    if (auto* cfg = app.module_config("PGHTTP")) {
        if (cfg->contains("endpoints") && (*cfg)["endpoints"].is_array())
            for (auto& e : (*cfg)["endpoints"])
                if (e.is_string())
                    endpoints_.push_back(e.get<std::string>());
    }
    if (endpoints_.empty())
        endpoints_.push_back("/api/*");
}

// ─── check_location ─────────────────────────────────────────────────────────

bool PGHTTP::check_location(const HttpRequest& req) const
{
    return match_path(req.path, endpoints_);
}

// ─── init_methods ───────────────────────────────────────────────────────────

void PGHTTP::init_methods()
{
    add_method("GET",    [this](auto& req, auto& resp) { do_get(req, resp); });
    add_method("POST",   [this](auto& req, auto& resp) { do_post(req, resp); });
    add_method("PUT",    [this](auto& req, auto& resp) { do_put(req, resp); });
    add_method("PATCH",  [this](auto& req, auto& resp) { do_patch(req, resp); });
    add_method("DELETE", [this](auto& req, auto& resp) { do_delete(req, resp); });
}

// ─── Method handlers ────────────────────────────────────────────────────────

void PGHTTP::do_get(const HttpRequest& req, HttpResponse& resp)
{
    pq_dispatch(req, resp, "http.get", false);
}

void PGHTTP::do_post(const HttpRequest& req, HttpResponse& resp)
{
    pq_dispatch(req, resp, "http.post", true);
}

void PGHTTP::do_put(const HttpRequest& req, HttpResponse& resp)
{
    pq_dispatch(req, resp, "http.put", true);
}

void PGHTTP::do_patch(const HttpRequest& req, HttpResponse& resp)
{
    pq_dispatch(req, resp, "http.patch", true);
}

void PGHTTP::do_delete(const HttpRequest& req, HttpResponse& resp)
{
    pq_dispatch(req, resp, "http.delete", true);
}

// ─── pq_dispatch ────────────────────────────────────────────────────────────

namespace
{

/// Well-formed UTF-8 (RFC 3629): no overlong form, no surrogate, nothing past
/// U+10FFFF — the same rule the JSON serializer and the database apply.
bool is_valid_utf8(std::string_view s)
{
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    const auto* end = p + s.size();

    while (p < end) {
        const unsigned char c = *p;
        if (c < 0x80) {
            ++p;
            continue;
        }

        std::size_t len;
        unsigned char lo = 0x80, hi = 0xBF;   // range of the second byte
        if (c >= 0xC2 && c <= 0xDF) {
            len = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            len = 3;
            if (c == 0xE0) lo = 0xA0;         // overlong
            if (c == 0xED) hi = 0x9F;         // surrogates
        } else if (c >= 0xF0 && c <= 0xF4) {
            len = 4;
            if (c == 0xF0) lo = 0x90;         // overlong
            if (c == 0xF4) hi = 0x8F;         // past U+10FFFF
        } else {
            return false;
        }

        if (static_cast<std::size_t>(end - p) < len)
            return false;
        if (p[1] < lo || p[1] > hi)
            return false;
        for (std::size_t i = 2; i < len; ++i)
            if (p[i] < 0x80 || p[i] > 0xBF)
                return false;
        p += len;
    }
    return true;
}

/// Validates a JSON text without building it, as json::accept() does, and
/// stops at the first string or key that decodes to one holding a NUL.
struct NulStringSax
{
    using json = nlohmann::json;

    bool found_nul = false;

    bool check(const std::string& s)
    {
        if (s.find('\0') != std::string::npos) {
            found_nul = true;
            return false;
        }
        return true;
    }

    bool null() { return true; }
    bool boolean(bool) { return true; }
    bool number_integer(json::number_integer_t) { return true; }
    bool number_unsigned(json::number_unsigned_t) { return true; }
    bool number_float(json::number_float_t, const json::string_t&) { return true; }
    bool string(json::string_t& s) { return check(s); }
    bool binary(json::binary_t&) { return true; }
    bool start_object(std::size_t) { return true; }
    bool key(json::string_t& s) { return check(s); }
    bool end_object() { return true; }
    bool start_array(std::size_t) { return true; }
    bool end_array() { return true; }
    template <class Exception>
    bool parse_error(std::size_t, const std::string&, const Exception&)
    {
        return false;
    }
};

} // namespace

void PGHTTP::pq_dispatch(const HttpRequest& req, HttpResponse& resp,
                          std::string_view pg_func, bool has_body)
{
    // No value passed on can hold a NUL byte: a raw one would cut the
    // statement. A request that carries a raw one — in the body, or decoded
    // from %00 in a query parameter or a form field — is answered 400 before
    // any SQL is built. The path is not percent-decoded, and the HTTP parser
    // refuses a NUL in a header. A JSON body may spell one as the escape
    // \u0000: that is valid JSON, but jsonb in the database refuses it, so a
    // string or a key holding one is answered 400 here as well.
    //
    // Every header, query parameter and form field is serialized to JSON,
    // which requires valid UTF-8; a value that is not would throw there and
    // cost the client its connection. Such a request, and one whose path is
    // not UTF-8, is answered 400 too — after the NUL checks.
    constexpr std::string_view nul_byte = "the request contains a NUL byte";
    constexpr std::string_view not_utf8 = "the request is not valid UTF-8";
    auto nul_in = [](std::string_view s) { return s.find('\0') != std::string_view::npos; };
    auto bad_request = [&resp](std::string_view why) {
        reply_error(resp, HttpStatus::bad_request, std::string(why));
    };

    for (const auto& [k, v] : req.params) {
        if (nul_in(k) || nul_in(v)) {
            bad_request(nul_byte);
            return;
        }
    }

    std::string body_json;

    if (has_body) {
        // Determine body content: JSON passthrough or form-to-json conversion
        auto ct = req.content_type();
        std::transform(ct.begin(), ct.end(), ct.begin(),
                       [](unsigned char c) { return std::tolower(c); });

        if (req.body.empty()) {
            body_json = "null";
        } else if (nul_in(req.body)) {
            bad_request(nul_byte);
            return;
        } else if (ct.find("application/json") != std::string::npos) {
            // The body is passed on verbatim and cast to json in the statement;
            // one that is not JSON would fail that cast before the function is
            // called and come back as a 500 carrying the database's message.
            // It is a malformed request: answered 400 here, never sent to SQL.
            // The parser skips a leading UTF-8 byte order mark the json cast
            // refuses, so one is refused here too. The parser is stricter than
            // the cast in one corner: a number out of the double range is
            // answered 400. It decodes every string and key, so an
            // escaped \u0000 is seen here as the NUL it stands for, and an
            // escaped backslash followed by "u0000" is not.
            constexpr std::string_view bom = "\xEF\xBB\xBF";
            NulStringSax sax;
            if (req.body.starts_with(bom) || !nlohmann::json::sax_parse(req.body, &sax)) {
                bad_request(sax.found_nul ? nul_byte : "the request body is not valid JSON");
                return;
            }
            body_json = pq_quote_literal(req.body);
        } else {
            auto form = parse_form_body(req.body);
            for (const auto& [k, v] : form.items()) {
                // parse_form_body yields strings only; anything else is refused
                // rather than read as one.
                if (nul_in(k) || !v.is_string() || nul_in(v.get_ref<const std::string&>())) {
                    bad_request(nul_byte);
                    return;
                }
            }
            for (const auto& [k, v] : form.items()) {
                if (!is_valid_utf8(k) || !is_valid_utf8(v.get_ref<const std::string&>())) {
                    bad_request(not_utf8);
                    return;
                }
            }
            body_json = pq_quote_literal(form.dump());
        }
    }

    // After every NUL check, so that a NUL is always the answer when the
    // request holds one. The path goes into the statement as text, which the
    // database refuses when it is not UTF-8; it is not percent-decoded and
    // the HTTP parser refuses a raw byte above 0x7F in it, so its check is
    // defensive.
    bool utf8 = is_valid_utf8(req.path);
    for (const auto& [k, v] : req.params)
        utf8 = utf8 && is_valid_utf8(k) && is_valid_utf8(v);
    for (const auto& [k, v] : req.headers)
        utf8 = utf8 && is_valid_utf8(k) && is_valid_utf8(v);
    if (!utf8) {
        bad_request(not_utf8);
        return;
    }

    auto path_q    = pq_quote_literal(req.path);
    auto headers_j = headers_to_json(req.headers);
    auto params_j  = params_to_json(req.params);

    std::string sql;

    if (has_body) {
        sql = fmt::format("SELECT * FROM {}({}, {}::jsonb, {}::jsonb, {}::json)",
                          pg_func, path_q, pq_quote_literal(headers_j),
                          pq_quote_literal(params_j), body_json);
    } else {
        sql = fmt::format("SELECT * FROM {}({}, {}::jsonb, {}::jsonb)",
                          pg_func, path_q, pq_quote_literal(headers_j),
                          pq_quote_literal(params_j));
    }

    // quiet: the statement carries the request as the outside world sent it —
    // every header (Authorization: an OCPI partner's `Token …`, Basic, Cookie),
    // the query string and the body (OCPI /credentials exchanges tokens in it;
    // webhooks bring payer data). PgPool logs statement text, and a dedicated
    // postgres.log keeps it at debug, so without this every call of a partner
    // would write its credential there. Method, path and status stay in the
    // access log of the proxy in front.
    exec_sql(pool_, req, resp, std::move(sql),
        [](std::shared_ptr<HttpConnection> conn, std::vector<PgResult> results) {
            HttpResponse r;
            r.set_header("Content-Type", "application/json");

            if (results.empty() || !results[0].ok()) {
                std::string err_msg = results.empty()
                    ? "no result"
                    : (results[0].error_message() ? results[0].error_message() : "unknown error");
                reply_error(r, HttpStatus::internal_server_error, err_msg);
                conn->send_response(r);
                return;
            }

            const auto& res = results[0];

            if (res.rows() == 0 || res.columns() == 0) {
                r.set_status(HttpStatus::no_content);
                conn->send_response(r);
                return;
            }

            // The PG function returns the result in column 0
            const char* val = res.value(0, 0);
            std::string body = val ? val : "null";

            // Check for application-level error in the response JSON
            std::string error_message;
            int error_code = check_pg_error(body, error_message);

            if (error_code != 0) {
                r.set_status(error_code_to_status(error_code))
                 .set_body(body, "application/json");
            } else {
                r.set_status(HttpStatus::ok)
                 .set_body(body, "application/json");
            }

            conn->send_response(r);
        },
        /*quiet=*/true);
}

} // namespace apostol

#endif // WITH_POSTGRESQL
