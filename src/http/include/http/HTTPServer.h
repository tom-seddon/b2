#ifndef HEADER_1D01A764189346A683C7422A889709E4 // -*- mode:c++ -*-
#define HEADER_1D01A764189346A683C7422A889709E4

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

//#include "conf.h"

#include <memory>
#include <string>

struct LogSet;
class HTTPServer;
class HTTPRequest;
class HTTPResponse;
struct HTTPResponseData;

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class HTTPHandler : public std::enable_shared_from_this<HTTPHandler> {
  public:
    virtual ~HTTPHandler() = 0;

    // Called to indicate that a request was received, and it wasn't obviously
    // invalid. If no further checks fail, ThreadHandleRequest will be called.
    //
    // This mainly exists for testing purposes.
    //
    // Default impl does nothing.
    virtual void ThreadReceivedRequest(const HTTPServer *server, const HTTPRequest &request);

    // Called to handle a request.
    virtual bool ThreadHandleRequest(HTTPResponse *response, HTTPServer *server, HTTPRequest &&request) = 0;

  protected:
  private:
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class HTTPServer {
  public:
    HTTPServer();

    // blocks until HTTP server definitely stopped.
    virtual ~HTTPServer() = 0;

    HTTPServer(const HTTPServer &) = delete;
    HTTPServer &operator=(const HTTPServer &) = delete;

    HTTPServer(HTTPServer &&) = delete;
    HTTPServer &operator=(HTTPServer &&) = delete;

    // If required_bearer_token is empty, there's no authentication.
    virtual bool Start(int port, std::string required_bearer_token, const LogSet &logs) = 0;
    virtual int GetListenPort() = 0;

    virtual void SetHandler(std::shared_ptr<HTTPHandler> handler) = 0;

    void SendResponse(const HTTPRequest &request, HTTPResponse response);
    virtual void SendResponse(const HTTPResponseData &response_data, HTTPResponse response) = 0;

  protected:
  private:
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::unique_ptr<HTTPServer> CreateHTTPServer();

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#endif
