#include <shared/system.h>
#include <rpc/rpc.h>
#include <rpc/rpc_client.h>
#include <shared/log.h>

LOG_DEFINE(STDOUT, "", &log_printer_stdout_and_debugger, true);
LOG_DEFINE(STDERR, "", &log_printer_stderr_and_debugger, true);
static const LogSet logs{LOG(STDOUT), LOG(STDERR), LOG(STDERR)};

int main(int argc, char *argv[]) {
    if (argc < 3) {
        fprintf(stderr, "Syntax: %s PATH METHOD (ARGS...)\n", argv[0]);
        return EXIT_FAILURE;
    }

    RPCRequest request;
    request.method = argv[2];
    if (argc > 3) {
        request.params = nlohmann::json::array_t{};
        for (int i = 3; i < argc; ++i) {
            request.params.push_back(argv[i]);
        }
    }

    if (!SendRPCRequest(argv[1], request, logs)) {
        fprintf(stderr, "FATAL: SendRPCRequest failed\n");
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
