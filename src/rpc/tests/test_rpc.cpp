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
    void ThreadHandleRequest(RPCRequest &&request) const {
        printf("hello: %s\n", request.method.c_str());
    }

  protected:
  private:
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

int main() {
#ifdef _MSC_VER
    _CrtSetDbgFlag(_CrtSetDbgFlag(_CRTDBG_REPORT_FLAG) | _CRTDBG_LEAK_CHECK_DF);
    _CrtSetDbgFlag(_CrtSetDbgFlag(_CRTDBG_REPORT_FLAG) | _CRTDBG_CHECK_ALWAYS_DF);
#endif

    auto server = CreateRPCServer();

    auto handler = std::make_shared<TestRPCHandler>();

    server->SetHandler(handler);

    std::string path = strprintf("\\\\.\\pipe\\test_rpc.%d", getpid());
    TEST_TRUE(server->Start(path, logs));
}
