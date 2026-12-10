idf_component_register(
    SRCS
        "src/http/HttpMessage.cc"
        "src/http/HttpParser.cc"
        "src/http/HttpSerializer.cc"
        "src/http/MultipartReader.cc"
        "src/http/WsCodec.cc"
        "src/server/HttpResponse.cc"
        "src/server/HttpRequest.cc"
        "src/server/HttpHandler.cc"
        "src/server/HttpServer.cc"
        "src/server/WebSocket.cc"
        "src/server/Handshake.cc"
        "src/server/WebAuthentication.cc"
        "src/client/HttpClient.cc"
        "src/client/WsClient.cc"
    INCLUDE_DIRS
        "include"
    REQUIRES
        "my-asynctcp"   # net::ITransport / net::ConnTransport
        "my-tls"        # net::TlsTransport
        "mbedtls"
)
