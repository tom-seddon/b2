#include <shared/system.h>
#include <rpc/rpc_client.h>
#include <uv.h>
#include <shared/pushwarn_json.hpp.h>
#include <nlohmann/json.hpp>
#include <shared/popwarn.h>
#include "rpc_internal.h"
#include <rpc/rpc.h>
#include <type_traits>
#include <shared/log.h>

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct RequestState {
    const std::string *str = nullptr; //not null once initialised
    bool success = false;
    const LogSet *logs = nullptr; //not null once initialised
    uv_loop_t loop{};
    uv_pipe_t pipe{};
    uv_write_t write{};
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static void HandleWritten(uv_write_t *req, int status) {
    auto rs = (RequestState *)req->data;

    if (status == 0) {
        rs->success = true;
    } else {
        LogUVFailure(&rs->logs->e, status, "write failed");
        return;
    }

    uv_stop(&rs->loop);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static void HandleConnect(uv_connect_t *req, int status) {
    auto rs = (RequestState *)req->data;

    if (status != 0) {
        LogUVFailure(&rs->logs->e, status, "connect failed");
        uv_stop(&rs->loop);
        return;
    }

    uv_buf_t buf = uv_buf_init(const_cast<char *>(rs->str->data()), (unsigned)rs->str->size());
    rs->write.data = rs;
    int rc = uv_write(&rs->write, (uv_stream_t *)&rs->pipe, &buf, 1, &HandleWritten);
    if (rc != 0) {
        LogUVFailure(&rs->logs->e, rc, "uv_write (connect callback) failed");
        uv_stop(&rs->loop);
        return;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool SendRPCRequest(const std::string &path, const RPCRequest &request, const LogSet &logs) {
    std::string request_str = nlohmann::json(request).dump();

    bool good = SendRPCRequestData(path, request_str, logs);
    return good;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool SendRPCRequestData(const std::string &path, const std::string &data, const LogSet &logs) {
    int rc;
    RequestState rs;

    {
        rs.logs = &logs;
        rs.str = &data;

        //if (rs.str.size() > MAX_REQUEST_SIZE_BYTES) {
        //    logs.e.f("Data too large to send\n");
        //    return false;
        //}

        rc = uv_loop_init(&rs.loop);
        if (rc != 0) {
            LogUVFailure(&logs.e, rc, "uv_loop_init");
            goto done;
        }
        rs.loop.data = &rs;

        rc = uv_pipe_init(&rs.loop, &rs.pipe, 0); //0=not IPC
        if (rc != 0) {
            LogUVFailure(&logs.e, rc, "uv_pipe_init");
            goto done;
        }
        rs.pipe.data = &rs;

        uv_connect_t connect{};
        connect.data = &rs;
        uv_pipe_connect(&connect, &rs.pipe, path.c_str(), &HandleConnect);

        // Don't check the result of uv_run; it's always finished with a
        // uv_stop, so it'll always fail.
        uv_run(&rs.loop, UV_RUN_DEFAULT);
    }

done:
    if (rs.loop.data) {
        if (rs.pipe.data) {
            rs.pipe.data = nullptr;
            uv_close((uv_handle_t *)&rs.pipe, nullptr);
        }

        uv_run(&rs.loop, UV_RUN_DEFAULT);
    }

    uv_loop_close(&rs.loop);
    rs.loop = {};

    return rs.success;
}
