#define _CRT_DECLARE_NONSTDC_NAMES 1
#include <shared/system.h>
#include <shared/testing.h>
#include <rpc/rpc.h>
#include <rpc/RPCServer.h>
#include <rpc/rpc_client.h>
#if SYSTEM_WINDOWS
#include <process.h>
#else
#include <unistd.h>
#endif
#include <shared/strings.h>
#include <shared/log.h>

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

LOG_DEFINE(STDOUT, "", &log_printer_stdout_and_debugger, true);
LOG_DEFINE(STDERR, "", &log_printer_stderr_and_debugger, true);
static const LogSet logs{LOG(STDOUT), LOG(STDERR), LOG(STDERR)};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class TestRPCHandler : public RPCHandler {
  public:
    std::atomic<bool> ever_handled{false};
    std::map<std::string, std::vector<nlohmann::json>> requests_received;

    void ThreadHandleRequest(RPCRequest &&request) override {
        printf("hello: %s\n", request.method.c_str());

        this->ever_handled.store(true, std::memory_order_release);
        this->requests_received[request.method].push_back(request.params);
    }

  protected:
  private:
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static std::string GetServerPath() {
#if SYSTEM_WINDOWS
    // Named pipe, so it has to be \\.\pipe\blahblah.
    std::string path = strprintf("\\\\.\\pipe\\test_rpc.%d", getpid());
    return path;
#else
    // Unix domain socket.
#error
#endif
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static void TestOneRequest() {
    auto server = CreateRPCServer();

    auto handler = std::make_shared<TestRPCHandler>();

    server->SetHandler(handler);

    TEST_TRUE(server->Start(GetServerPath(), logs));
    server->SetHandler(handler);

    RPCRequest request;
    request.method = "hello";

    TEST_TRUE(SendRPCRequest(GetServerPath(), request, logs));

    while (!handler->ever_handled.load(std::memory_order_acquire)) {
        SleepMS(1);
    }

    TEST_TRUE(handler->requests_received["hello"].size() == 1);
    TEST_TRUE(handler->requests_received["hello"][0].is_null());
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class TestRequestHandler : public RPCHandler {
  public:
    std::atomic<bool> connected{false};
    std::atomic<size_t> num_rejects[RPCServerRejectReason_Count]{};
    std::atomic<size_t> total_num_rejects{};
    std::atomic<bool> request{false};

    void ThreadOnConnect() override {
        this->connected.store(true, std::memory_order_release);
    }

    bool AnyRejects() const {
    }

    void ThreadOnRequestRejected(RPCServerRejectReason reason) override {
        LockGuard<Mutex> lock(m_mutex);

        this->num_rejects[reason].fetch_add(1, std::memory_order_acq_rel);
        this->total_num_rejects.fetch_add(1, std::memory_order_acq_rel);
    }

    void ThreadHandleRequest(RPCRequest &&) override {
        this->request.store(true, std::memory_order_release);
    }

  protected:
  private:
    mutable Mutex m_mutex;
    std::map<RPCServerRejectReason, size_t> m_reject_reasons;
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static void TestRequestTooLarge() {
    auto server = CreateRPCServer();
    auto handler = std::make_shared<TestRequestHandler>();
    server->SetHandler(handler);
    TEST_TRUE(server->Start(GetServerPath(), logs));

    // (the actual contents are unimportant, provided the JSON size is too
    // much...)
    RPCRequest request;
    request.method = "hello";
    request.params = std::string(MAX_REQUEST_SIZE_BYTES * 2, '*');

    if (!SendRPCRequest(GetServerPath(), request, logs)) {
        // That's fine. Provided it fails, it fails.
    } else {
        // Sigh. Couldn't figure out how to exercise this case on Windows.
        while (!handler->connected.load(std::memory_order_acquire)) {
            SleepMS(1);
        }

        while (handler->total_num_rejects.load(std::memory_order_acquire) == 0 &&
               !handler->request.load(std::memory_order_acquire)) {
            SleepMS(1);
        }
    }

    TEST_TRUE(handler->connected.load(std::memory_order_acquire));
    TEST_EQ_UU(handler->total_num_rejects.load(std::memory_order_acquire), 1);
    TEST_EQ_UU(handler->num_rejects[RPCServerRejectReason_RequestTooLarge].load(std::memory_order_acquire), 1);
    TEST_FALSE(handler->request.load(std::memory_order_acquire));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static void TestInvalidJSON() {
    auto server = CreateRPCServer();
    auto handler = std::make_shared<TestRequestHandler>();
    server->SetHandler(handler);
    TEST_TRUE(server->Start(GetServerPath(), logs));

    std::string str = "xxx";

    TEST_TRUE(SendRPCRequestData(GetServerPath(), str, logs));

    while (handler->total_num_rejects.load(std::memory_order_acquire) == 0) {
        SleepMS(1);
    }

    TEST_TRUE(handler->connected.load(std::memory_order_acquire));
    TEST_EQ_UU(handler->total_num_rejects.load(std::memory_order_acquire), 1);
    TEST_EQ_UU(handler->num_rejects[RPCServerRejectReason_InvalidJSON].load(std::memory_order_acquire), 1);
    TEST_FALSE(handler->request.load(std::memory_order_acquire));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static void TestInvalidRequestJSON() {
    auto server = CreateRPCServer();
    auto handler = std::make_shared<TestRequestHandler>();
    server->SetHandler(handler);
    TEST_TRUE(server->Start(GetServerPath(), logs));

    std::string str = "[]";

    TEST_TRUE(SendRPCRequestData(GetServerPath(), str, logs));

    while (handler->total_num_rejects.load(std::memory_order_acquire) == 0) {
        SleepMS(1);
    }

    TEST_TRUE(handler->connected.load(std::memory_order_acquire));
    TEST_EQ_UU(handler->total_num_rejects.load(std::memory_order_acquire), 1);
    TEST_EQ_UU(handler->num_rejects[RPCServerRejectReason_InvalidRequestJSON].load(std::memory_order_acquire), 1);
    TEST_FALSE(handler->request.load(std::memory_order_acquire));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

int main() {
#ifdef _MSC_VER
    _CrtSetDbgFlag(_CrtSetDbgFlag(_CRTDBG_REPORT_FLAG) | _CRTDBG_LEAK_CHECK_DF);
    _CrtSetDbgFlag(_CrtSetDbgFlag(_CRTDBG_REPORT_FLAG) | _CRTDBG_CHECK_ALWAYS_DF);
    //_CrtSetBreakAlloc(295);
#endif

    // Do it twice, to ensure the pipe's name got cleaned up correctly.
    TestOneRequest();
    TestOneRequest();

    TestRequestTooLarge();

    TestInvalidJSON();

    TestInvalidRequestJSON();
}
