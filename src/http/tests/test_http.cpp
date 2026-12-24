#include <shared/system.h>
#include <shared/testing.h>
#include <shared/mutex.h>
#include <http/HTTPServer.h>
#include <http/HTTPClient.h>
#include <http/http.h>
#include <shared/log.h>
#include <set>

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

LOG_DEFINE(STDOUT, "", &log_printer_stdout_and_debugger, true);
LOG_DEFINE(STDERR, "", &log_printer_stderr_and_debugger, true);

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class HTTPTestHandler : public HTTPHandler {
  public:
    void ThreadReceivedRequest(const HTTPServer *server, const HTTPRequest &request) override {
        (void)server;

        m_requests.push_back(request);
    }

    bool ThreadHandleRequest(HTTPResponse *response, HTTPServer *server, HTTPRequest &&request) override {
        (void)server, (void)request;

        LockGuard<Mutex> lock(m_mutex);

        *response = HTTPResponse::OK();

        return true;
    }

    std::vector<HTTPRequest> GetRequests() const {
        LockGuard<Mutex> lock(m_mutex);

        return m_requests;
    }

  protected:
  private:
    mutable Mutex m_mutex;
    std::vector<HTTPRequest> m_requests;
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static const int PORT = 0xbbcd;

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// base64 encode of "TestData"
static const std::string BEARER_TOKEN = "VGVzdERhdGE=";

static void MaybeAddBearerToken(HTTPRequest *request, bool add) {
    if (add) {
        request->SetHeaderValue(AUTHORIZATION, BEARER + " " + BEARER_TOKEN);
    }
}

static void Test(bool require_token, bool submit_token) {
    LogSet logs{LOG(STDOUT), LOG(STDERR), LOG(STDERR)};

    std::unique_ptr<HTTPServer> server = CreateHTTPServer();

    TEST_TRUE(server->Start(PORT, require_token ? BEARER_TOKEN : "", &logs));

    auto handler = std::make_shared<HTTPTestHandler>();
    server->SetHandler(handler);

    {
        std::string base_url = "http://127.0.0.1:" + std::to_string(PORT) + "/test_url";

        std::unique_ptr<HTTPClient> client = CreateHTTPClient();
        client->SetLogs(&logs);
        client->SetVerbose(true);

        int wanted_status;
        if (require_token) {
            if (submit_token) {
                wanted_status = 200;
            } else {
                wanted_status = 401;
            }
        } else {
            wanted_status = 200;
        }

        {
            HTTPRequest request(base_url);
            MaybeAddBearerToken(&request, submit_token);
            HTTPResponse response;
            int status = client->SendRequest(request, &response);
            TEST_EQ_II(status, wanted_status);
        }

        {
            HTTPRequest request(base_url + "?key=value");
            MaybeAddBearerToken(&request, submit_token);
            HTTPResponse response;
            int status = client->SendRequest(request, &response);
            TEST_EQ_II(status, wanted_status);
        }

        {
            HTTPRequest request(base_url);
            MaybeAddBearerToken(&request, submit_token);
            request.SetHeaderValue("X-TestHeader", "helloo");
            request.content_type = HTTP_TEXT_CONTENT_TYPE;
            request.body = {'h', 'e', 'l', 'l', 'o', 'o', '\n', '\r'};
            request.method = "POST";
            HTTPResponse response;
            int status = client->SendRequest(request, &response);
            TEST_EQ_II(status, wanted_status);
        }
    }

    std::vector<HTTPRequest> requests = handler->GetRequests();

    TEST_EQ_UU(requests.size(), 3);

    TEST_EQ_SS(requests[0].url_path, "/test_url");
    TEST_TRUE(requests[0].query.empty());
    TEST_EQ_SS(requests[0].url, "/test_url");

    TEST_EQ_SS(requests[1].url_path, "/test_url");
    TEST_EQ_UU(requests[1].query.size(), 1);
    TEST_EQ_SS(requests[1].query[0].key, "key");
    TEST_EQ_SS(requests[1].query[0].value, "value");

    TEST_EQ_SS(requests[2].url_path, "/test_url");
    TEST_TRUE(requests[2].query.empty());
    TEST_EQ_SS(requests[2].url, "/test_url");
    TEST_NON_NULL(requests[2].GetHeaderValue("X-TestHeader"));
    TEST_EQ_SS(*requests[2].GetHeaderValue("X-TestHeader"), "helloo");
    TEST_NON_NULL(requests[2].GetHeaderValue("Content-Type"));
    TEST_EQ_SS(*requests[2].GetHeaderValue("Content-Type"), HTTP_TEXT_CONTENT_TYPE);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

int main() {

    Test(false, false);
    Test(false, true);
    Test(true, false);
    Test(true, true);

    return 0;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////
