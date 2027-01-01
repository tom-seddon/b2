#ifndef HEADER_4ABEE8FAAAAA4485854C8679F83013AD // -*- mode:c++ -*-
#define HEADER_4ABEE8FAAAAA4485854C8679F83013AD

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct LogSet;
struct RPCRequest;

#include <nlohmann/json_fwd.hpp>
#include <memory>
#include <string>

#include <shared/enum_decl.h>
#include "RPCServer.inl"
#include <shared/enum_end.h>

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class RPCHandler : public std::enable_shared_from_this<RPCHandler> {
  public:
    virtual ~RPCHandler() = 0;

    // Called to indicate a client did connect - the request may or may not be
    // handled.
    //
    // Default impl does nothing.
    virtual void ThreadOnConnect();

    // Called to indicate a request was rejected.
    //
    // Default impl does nothing.
    virtual void ThreadOnRequestRejected(RPCServerRejectReason reason);

    // Called to handle a request.
    virtual void ThreadHandleRequest(RPCRequest &&request) = 0;

  protected:
  private:
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class RPCServer {
  public:
    RPCServer() = default;

    // blocks until server definitely stopped.
    virtual ~RPCServer() = 0;

    RPCServer(const RPCServer &) = delete;
    RPCServer &operator=(const RPCServer &) = delete;

    RPCServer(RPCServer &&) = delete;
    RPCServer &operator=(RPCServer &&) = delete;

    // If path is empty, a default will be picked.
    virtual bool Start(const std::string &path, const LogSet &logs) = 0;

    virtual void SetHandler(std::shared_ptr<RPCHandler> handler) = 0;

  protected:
  private:
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::unique_ptr<RPCServer> CreateRPCServer();

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#endif
