#include <shared/system.h>
#include <rpc/rpc.h>
#include <rpc/RPCServer.h>
#include <shared/log.h>

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

LOG_DEFINE(STDOUT, "", &log_printer_stdout_and_debugger, true);
LOG_DEFINE(STDERR, "", &log_printer_stderr_and_debugger, true);
static const LogSet logs{LOG(STDOUT), LOG(STDERR), LOG(STDERR)};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class Handler : public RPCHandler {
  public:
    void ThreadOnConnect() {
        m_log.f("%s\n", __func__);
    }

    void ThreadOnRequestRejected() {
        m_log.f("%s\n", __func__);
    }

    void ThreadHandleRequest(RPCRequest &&request) {
        m_log.f("%s: ", __func__);
        LogIndenter indent(&m_log);

        m_log.f("Method: %s\n", request.method.c_str());

        m_log.f("Params: ");
        LogIndenter indent2(&m_log);

        std::string params_str = request.params.dump(4);
        m_log.s(params_str.c_str());

        m_log.EnsureBOL();
    }

  protected:
  private:
    Log m_log{"", &log_printer_stdout_and_debugger, true};
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

int main(int argc, char *argv[]) {
    if (argc != 2) {
        fprintf(stderr, "Syntax: %s PATH\n", argv[0]);
        return EXIT_FAILURE;
    }

    auto handler = std::make_shared<Handler>();

    auto server = CreateRPCServer();
    server->SetHandler(handler);

    if (!server->Start(argv[1], logs)) {
        fprintf(stderr, "FATAL: failed to start server\n");
        return EXIT_FAILURE;
    }

    for (;;) {
        SleepMS(1000);
    }
}
