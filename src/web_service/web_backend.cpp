// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <mutex>
#include <string>
#include <string_view>

#include <fmt/ranges.h>
#include "common/httplib.h"

#include "common/net/ca_store.h"

#include "common/logging.h"
#include "common/string_util.h"
#include "web_service/web_backend.h"
#include "web_service/web_result.h"

namespace WebService {

constexpr std::array<const char, 1> API_VERSION{'1'};

constexpr std::size_t TIMEOUT_SECONDS = 30;

std::string ServerOrigin(std::string_view address) {
    constexpr std::string_view separator{"://"};
    std::string scheme{"https"};
    if (const auto end = address.find(separator); end != std::string_view::npos) {
        scheme = Common::ToLower(std::string{address.substr(0, end)});
        address.remove_prefix(end + separator.size());
    }
    while (address.starts_with('/')) {
        address.remove_prefix(1);
    }
    while (address.ends_with('/')) {
        address.remove_suffix(1);
    }
    if (address.empty() || (scheme != "https" && scheme != "http")) {
        return {};
    }
    return fmt::format("{}{}{}", scheme, separator, address);
}

struct Client::Impl {
    Impl(std::string host_, std::string username_, std::string token_)
        : host{ServerOrigin(host_)}, username{std::move(username_)}, token{std::move(token_)} {
        std::scoped_lock lock{jwt_cache.mutex};
        if (this->username == jwt_cache.username && this->token == jwt_cache.token) {
            jwt = jwt_cache.jwt;
        }
    }

    /// A generic function handles POST, GET and DELETE request together
    WebResult GenericRequest(const std::string& method, const std::string& path,
                             const std::string& data, bool allow_anonymous,
                             const std::string& accept) {
        if (jwt.empty()) {
            const WebResult login = UpdateJWT();
            if (login.result_code != WebResult::Code::Success && !allow_anonymous) {
                LOG_ERROR(WebService, "{} {}: {}", method, path, login.result_string);
                return login;
            }
        }

        auto result = GenericRequest(method, path, data, accept, jwt);
        if (result.result_string == "401") {
            // Try again with new JWT
            const WebResult login = UpdateJWT();
            if (login.result_code != WebResult::Code::Success) {
                if (allow_anonymous) {
                    return result;
                }
                LOG_ERROR(WebService, "{} {}: {}", method, path, login.result_string);
                return login;
            }
            result = GenericRequest(method, path, data, accept, jwt);
        }

        return result;
    }

    /**
     * A generic function with explicit authentication method specified
     * JWT is used if the jwt parameter is not empty
     * username + token is used if jwt is empty but username and token are
     * not empty anonymous if all of jwt, username and token are empty
     */
    WebResult GenericRequest(const std::string& method, const std::string& path,
                             const std::string& data, const std::string& accept,
                             const std::string& jwt_ = "", const std::string& username_ = "",
                             const std::string& token_ = "") {
        if (host.empty()) {
            LOG_ERROR(WebService, "Invalid web service address");
            return WebResult{WebResult::Code::InvalidURL, "Invalid URL", ""};
        }
        if (cli == nullptr) {
            cli = std::make_unique<httplib::Client>(host.c_str());
            // An address with a bad port leaves no client to configure
            if (cli->is_valid()) {
                cli->set_connection_timeout(TIMEOUT_SECONDS);
                cli->set_read_timeout(TIMEOUT_SECONDS);
                cli->set_write_timeout(TIMEOUT_SECONDS);
                Common::Net::ConfigureCaStore(*cli);
            }
        }
        // For an address it can't parse, such as "https://[::1", httplib makes a client without TLS
        if (!cli->is_valid() || (host.starts_with("https://") && cli->tls_context() == nullptr)) {
            LOG_ERROR(WebService, "Invalid URL {}", host + path);
            return WebResult{WebResult::Code::InvalidURL, "Invalid URL", ""};
        }

        httplib::Headers params;
        if (!jwt_.empty()) {
            params = {
                {std::string("Authorization"), fmt::format("Bearer {}", jwt_)},
            };
        } else if (!username_.empty()) {
            params = {
                {std::string("x-username"), username_},
                {std::string("x-token"), token_},
            };
        }

        if (!params.empty() && !warned_plain && host.starts_with("http://")) {
            LOG_WARNING(WebService, "The account is sent to {} without encryption", host);
            warned_plain = true;
        }

        params.emplace(std::string("api-version"),
                       std::string(API_VERSION.begin(), API_VERSION.end()));
        if (method != "GET") {
            params.emplace(std::string("Content-Type"), std::string("application/json"));
        }

        httplib::Request request;
        request.method = method;
        request.path = path;
        request.headers = params;
        request.body = data;

        httplib::Result result = cli->send(request);

        if (!result) {
            LOG_ERROR(WebService, "{} to {} failed: {}", method, host + path,
                      httplib::to_string(result.error()));
            return WebResult{WebResult::Code::LibError, "Null response", ""};
        }

        httplib::Response response = result.value();

        if (response.status >= 400) {
            LOG_ERROR(WebService, "{} to {} returned error status code: {}", method, host + path,
                      response.status);
            return WebResult{WebResult::Code::HttpError, std::to_string(response.status), ""};
        }

        auto content_type = response.headers.find("content-type");

        if (content_type == response.headers.end()) {
            LOG_ERROR(WebService, "{} to {} returned no content", method, host + path);
            return WebResult{WebResult::Code::WrongContent, "No content", ""};
        }

        if (content_type->second.find(accept) == std::string::npos) {
            LOG_ERROR(WebService, "{} to {} returned wrong content: {}", method, host + path,
                      content_type->second);
            return WebResult{WebResult::Code::WrongContent, "Wrong content", ""};
        }
        return WebResult{WebResult::Code::Success, "", response.body};
    }

    // Retrieve a new JWT from given username and token
    WebResult UpdateJWT() {
        if (username.empty() || token.empty()) {
            return WebResult{WebResult::Code::CredentialsMissing, "Credentials needed", ""};
        }

        auto result = GenericRequest("POST", "/jwt/internal", "", "text/html", "", username, token);
        if (result.result_code == WebResult::Code::Success && result.returned_data.empty()) {
            result = WebResult{WebResult::Code::WrongContent, "Empty reply", ""};
        }
        if (result.result_code != WebResult::Code::Success) {
            // Not just the number of an HTTP error, which would seem to be about the request
            result.result_string = fmt::format("Login failed: {}", result.result_string);
        } else {
            std::scoped_lock lock{jwt_cache.mutex};
            jwt_cache.username = username;
            jwt_cache.token = token;
            jwt_cache.jwt = jwt = result.returned_data;
        }
        return result;
    }

    std::string host;
    std::string username;
    std::string token;
    std::string jwt;
    std::unique_ptr<httplib::Client> cli;
    bool warned_plain{};

    struct JWTCache {
        std::mutex mutex;
        std::string username;
        std::string token;
        std::string jwt;
    };
    static inline JWTCache jwt_cache;
};

Client::Client(std::string host, std::string username, std::string token)
    : impl{std::make_unique<Impl>(std::move(host), std::move(username), std::move(token))} {}

Client::~Client() = default;

WebResult Client::PostJson(const std::string& path, const std::string& data, bool allow_anonymous) {
    return impl->GenericRequest("POST", path, data, allow_anonymous, "application/json");
}

WebResult Client::GetJson(const std::string& path, bool allow_anonymous) {
    return impl->GenericRequest("GET", path, "", allow_anonymous, "application/json");
}

WebResult Client::DeleteJson(const std::string& path, const std::string& data,
                             bool allow_anonymous) {
    return impl->GenericRequest("DELETE", path, data, allow_anonymous, "application/json");
}

WebResult Client::GetPlain(const std::string& path, bool allow_anonymous) {
    return impl->GenericRequest("GET", path, "", allow_anonymous, "text/plain");
}

WebResult Client::GetImage(const std::string& path, bool allow_anonymous) {
    return impl->GenericRequest("GET", path, "", allow_anonymous, "image/png");
}

WebResult Client::GetExternalJWT(const std::string& audience) {
    return impl->GenericRequest("POST", fmt::format("/jwt/external/{}", audience), "", false,
                                "text/html");
}

} // namespace WebService
