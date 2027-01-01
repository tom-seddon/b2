#include <shared/system.h>
#include <rpc/RPCServer.h>
#include <thread>
#include <uv.h>
#include <shared/mutex.h>
#include <shared/debug.h>
#include <shared/log.h>
#include <map>
#include <rpc/rpc.h>
#include "rpc_internal.h"

#include <shared/pushwarn_json.hpp.h>
#include <nlohmann/json.hpp>
#include <shared/popwarn.h>

#include <shared/enum_def.h>
#include <rpc/RPCServer.inl>
#include <shared/enum_end.h>

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

LOG_TAGGED_DEFINE(RPCSV, "rpc", "RPCSV", &log_printer_stdout_and_debugger, false);

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

template <class T>
static void ScalarDeleteCloseCallback(uv_handle_t *handle) {
    delete (T *)handle;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

RPCHandler::~RPCHandler() {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void RPCHandler::ThreadOnConnect() {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void RPCHandler::ThreadOnRequestRejected(RPCServerRejectReason reason) {
    (void)reason;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

RPCServer::~RPCServer() {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class RPCServerImpl : public RPCServer {
  public:
    RPCServerImpl();
    ~RPCServerImpl();

    bool Start(const std::string &path, const LogSet &logs) override;

    void SetHandler(std::shared_ptr<RPCHandler> handler) override;

  protected:
  private:
    struct Connection {
        uint64_t id = 0;
        uv_pipe_t pipe{};
        RPCServerImpl *server = nullptr;
        size_t read_index = 0;
        std::vector<uint8_t> data;
    };

    struct ThreadData {
        uv_pipe_t listen_pipe{};
        uint64_t next_connection_id = 1;
        std::map<uint64_t, Connection *> connection_by_id;
    };

    struct SharedData {
        uv_loop_t loop{};

        mutable Mutex mutex;
        std::shared_ptr<RPCHandler> handler;
    };

    SharedData m_sd;
    ThreadData m_td;
    std::thread m_thread;

    void CloseListenHandle();
    void ThreadMain();
    void CloseConnection(Connection *conn);
    void HandleMessage(const std::vector<unsigned char> &data);
    std::shared_ptr<RPCHandler> GetHandler() const;
    void Reject(RPCServerRejectReason reason);

    static void HandleNewConnection(uv_stream_t *server_pipe, int status);
    static void HandleReadAlloc(uv_handle_t *handle, size_t suggested_size, uv_buf_t *buf);
    static void HandleRead(uv_stream_t *stream, ssize_t num_read, const uv_buf_t *buf);
    static void StopAsyncCallback(uv_async_t *stop_async);
    static void HandleConnectionClose(uv_handle_t *handle);
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

RPCServerImpl::RPCServerImpl() {
    MUTEX_SET_NAME(m_sd.mutex, "RPCServer");
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

RPCServerImpl::~RPCServerImpl() {
    if (m_thread.joinable()) {
        auto stop_async = new uv_async_t{};
        stop_async->data = this;

        uv_async_init(&m_sd.loop, stop_async, &StopAsyncCallback);
        uv_async_send(stop_async);

        m_thread.join();
    }

    if (m_sd.loop.data) {
        // Handle any remaining callbacks.
        uv_run(&m_sd.loop, UV_RUN_DEFAULT);

        uv_loop_close(&m_sd.loop);
        m_sd.loop.data = nullptr;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool RPCServerImpl::Start(const std::string &path, const LogSet &logs) {
    ASSERT(!m_sd.loop.data);

    int rc = uv_loop_init(&m_sd.loop);
    if (rc != 0) {
        return LogUVFailure(&logs.e, rc, "uv_loop_init failed");
    }

    m_sd.loop.data = this;

    // 0 = not used for passing file handles.
    rc = uv_pipe_init(&m_sd.loop, &m_td.listen_pipe, 0);
    if (rc != 0) {
        return LogUVFailure(&logs.e, rc, "uv_pipe_init failed");
    }

    m_td.listen_pipe.data = this;

    rc = uv_pipe_bind(&m_td.listen_pipe, path.c_str());
    if (rc != 0) {
        this->CloseListenHandle();
        return LogUVFailure(&logs.e, rc, "uv_pipe_bind failed");
    }

    // despite what the docs say, the buffer does end up 0-terminated, and the
    // size needs to account for that. See:
    // https://github.com/libuv/libuv/issues/5617
    std::vector<char> pipe_name_buf(path.size() + 1);
    size_t pipe_name_size = pipe_name_buf.size();
    rc = uv_pipe_getsockname(&m_td.listen_pipe, pipe_name_buf.data(), &pipe_name_size);
    if (rc != 0) {
        this->CloseListenHandle();
        return LogUVFailure(&logs.e, rc, "uv_pipe_getsockname failed");
    }

    if (pipe_name_size + 1 != pipe_name_buf.size() ||
        !std::equal(path.begin(), path.end(), pipe_name_buf.begin())) {
        this->CloseListenHandle();
        logs.e.f("Couldn't set pipe name\n");
        return false;
    }

    rc = uv_listen((uv_stream_t *)&m_td.listen_pipe, 10, &HandleNewConnection);
    if (rc != 0) {
        this->CloseListenHandle();
        return LogUVFailure(&logs.e, rc, "uv_listen failed");
    }

    m_thread = std::thread([this]() -> void {
        this->ThreadMain();
    });

    logs.i.f("RPC server listening on: %s\n", pipe_name_buf.data());

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void RPCServerImpl::SetHandler(std::shared_ptr<RPCHandler> handler) {
    LockGuard<Mutex> lock(m_sd.mutex);

    m_sd.handler = std::move(handler);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void RPCServerImpl::CloseListenHandle() {
    if (m_td.listen_pipe.data) {
        uv_close((uv_handle_t *)&m_td.listen_pipe, nullptr);
        m_td.listen_pipe.data = nullptr;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void RPCServerImpl::ThreadMain() {
    int rc;

    SetCurrentThreadNamef("RPC Server");

    rc = uv_run(&m_sd.loop, UV_RUN_DEFAULT);
    (void)rc; //???
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void RPCServerImpl::CloseConnection(Connection *conn) {
    ASSERT(m_td.connection_by_id.count(conn->id) == 1);
    ASSERT(m_td.connection_by_id[conn->id] == conn);

    m_td.connection_by_id.erase(conn->id);

    uv_close((uv_handle_t *)&conn->pipe, &HandleConnectionClose);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void RPCServerImpl::HandleMessage(const std::vector<unsigned char> &data) {
    nlohmann::json j_request;

    try {
        j_request = nlohmann::json::parse(data.begin(), data.end());
    } catch (const nlohmann::json::exception &exc) {
        LOG(RPCSV).f("JSON parse failed: %s\n", exc.what());
        this->Reject(RPCServerRejectReason_InvalidJSON);
        return;
    }

    RPCRequest request;
    try {
        request = j_request.get<RPCRequest>();
    } catch (const nlohmann::json::exception &exc) {
        LOG(RPCSV).f("Request parse failed: %s\n", exc.what());
        this->Reject(RPCServerRejectReason_InvalidRequestJSON);
        return;
    }

    if (std::shared_ptr<RPCHandler> handler = this->GetHandler()) {
        handler->ThreadHandleRequest(std::move(request));
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::shared_ptr<RPCHandler> RPCServerImpl::GetHandler() const {
    LockGuard<Mutex> lock(m_sd.mutex);

    return m_sd.handler;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void RPCServerImpl::Reject(RPCServerRejectReason reason) {
    if (std::shared_ptr<RPCHandler> handler = this->GetHandler()) {
        handler->ThreadOnRequestRejected(reason);
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void RPCServerImpl::HandleNewConnection(uv_stream_t *server_pipe, int status) {
    auto server = (RPCServerImpl *)server_pipe->data;

    if (status != 0) {
        LogUVFailure(&LOG(RPCSV), status, "connection callback");
        return;
    }

    int rc;
    auto conn = new Connection{};

    // 0 = not used for passing file handles.
    rc = uv_pipe_init(server_pipe->loop, &conn->pipe, 0);
    if (rc != 0) {
        LogUVFailure(&LOG(RPCSV), rc, "uv_pipe_init (connection callback) failed");
        delete conn;
        return;
    }

    rc = uv_accept(server_pipe, (uv_stream_t *)&conn->pipe);
    if (rc != 0) {
        LogUVFailure(&LOG(RPCSV), rc, "uv_accept (connection callback) failed");
        delete conn;
        return;
    }

    conn->id = server->m_td.next_connection_id++;
    conn->pipe.data = conn;
    conn->server = server;

    ASSERT(server->m_td.connection_by_id.count(conn->id) == 0);
    server->m_td.connection_by_id[conn->id] = conn;

    rc = uv_read_start((uv_stream_t *)&conn->pipe, &HandleReadAlloc, &HandleRead);
    if (rc != 0) {
        LogUVFailure(&LOG(RPCSV), rc, "uv_read_start (connection callback) failed");
        conn->server->CloseConnection(conn);
        return;
    }

    if (std::shared_ptr<RPCHandler> handler = server->GetHandler()) {
        handler->ThreadOnConnect();
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static constexpr unsigned CHUNK_SIZE_BYTES = 4096;

void RPCServerImpl::HandleReadAlloc(uv_handle_t *handle, size_t suggested_size, uv_buf_t *buf) {
    (void)suggested_size;

    auto conn = (Connection *)handle->data;

    // make space for another 4 KB (the reserved size will grow appropriately)

    conn->read_index = conn->data.size();
    conn->data.resize(conn->data.size() + CHUNK_SIZE_BYTES);

    *buf = uv_buf_init((char *)&conn->data[conn->read_index], CHUNK_SIZE_BYTES);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void RPCServerImpl::HandleRead(uv_stream_t *stream, ssize_t num_read, const uv_buf_t *buf) {
    (void)buf;

    auto conn = (Connection *)stream->data;

    if (num_read == UV_EOF) {
        // (handle message)
        conn->server->HandleMessage(conn->data);
        conn->server->CloseConnection(conn);
    } else if (num_read < 0) {
        LogUVFailure(&LOG(RPCSV), (int)num_read, "connection read callback");
        conn->server->CloseConnection(conn);
    } else if (num_read == 0) {
        // Ignore.
    } else if (num_read > 0) {
        ASSERT(num_read <= CHUNK_SIZE_BYTES);
        conn->data.resize(conn->read_index + (size_t)num_read);

        if (conn->data.size() > MAX_REQUEST_SIZE_BYTES) {
            // Reject the message. It's just too large.
            conn->server->Reject(RPCServerRejectReason_RequestTooLarge);
            conn->server->CloseConnection(conn);
        }
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void RPCServerImpl::StopAsyncCallback(uv_async_t *stop_async) {
    auto server = (RPCServerImpl *)stop_async->loop->data;

    uv_print_all_handles(stop_async->loop, stderr);

    while (!server->m_td.connection_by_id.empty()) {
        server->CloseConnection(server->m_td.connection_by_id.begin()->second);
    }

    server->CloseListenHandle();

    uv_close((uv_handle_t *)stop_async, &ScalarDeleteCloseCallback<uv_async_t>);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void RPCServerImpl::HandleConnectionClose(uv_handle_t *handle) {
    auto conn = (Connection *)handle->data;

    delete conn;
    conn = nullptr;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::unique_ptr<RPCServer> CreateRPCServer() {
    return std::make_unique<RPCServerImpl>();
}
