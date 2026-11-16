#ifdef WITH_POSTGRESQL

#include "PGHTTP.hpp"

#include "apostol/http.hpp"
#include "apostol/http_utils.hpp"
#include "apostol/pg.hpp"
#include "apostol/pg_exec.hpp"
#include "apostol/pg_utils.hpp"

#include <algorithm>
#include <fmt/format.h>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>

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

void PGHTTP::pq_dispatch(const HttpRequest& req, HttpResponse& resp,
                          std::string_view pg_func, bool has_body)
{
    // No value passed on can hold a NUL byte: a raw one would cut the
    // statement. A request that carries a raw one — in the body, or decoded
    // from %00 in a query parameter or a form field — is answered 400 before
    // any SQL is built. The path is not percent-decoded, and the HTTP parser
    // refuses a NUL in a header. A JSON body may still spell one as the
    // escape \u0000: that is valid JSON, passes the check below and is
    // refused by jsonb in the database.
    constexpr std::string_view nul_byte = "the request contains a NUL byte";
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
            // accept() skips a leading UTF-8 byte order mark the json cast
            // refuses, so one is refused here too. accept() is stricter than
            // the cast in one corner: a number out of the double range is
            // answered 400.
            constexpr std::string_view bom = "\xEF\xBB\xBF";
            if (req.body.starts_with(bom) || !nlohmann::json::accept(req.body)) {
                bad_request("the request body is not valid JSON");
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
            body_json = pq_quote_literal(form.dump());
        }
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
