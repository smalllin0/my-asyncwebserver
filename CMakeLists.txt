set(AW_ASSETS_DIR "${CMAKE_CURRENT_LIST_DIR}/assets")
set(AW_404_HTML   "${AW_ASSETS_DIR}/404.html")

set(AW_404_GZ     "${AW_ASSETS_DIR}/aw_404.html.gz")

if(NOT EXISTS "${AW_404_HTML}")
    message(FATAL_ERROR "缺少 ${AW_404_HTML}，404 兜底页无法生成")
endif()

find_program(AW_GZIP gzip)
if(NOT AW_GZIP)
    message(FATAL_ERROR "未找到 gzip，无法压缩 404.html（请安装 gzip 或改用预生成的 .gz）")
endif()

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${AW_404_HTML}")

# 先压到临时文件，只有内容真变了才覆盖目标，避免每次配置刷新 mtime 触发无谓重链
execute_process(
    COMMAND "${AW_GZIP}" -9 -n -c "${AW_404_HTML}"
    OUTPUT_FILE "${AW_404_GZ}.tmp"
    RESULT_VARIABLE AW_GZ_RET
)
if(NOT AW_GZ_RET EQUAL 0)
    message(FATAL_ERROR "gzip 压缩 404.html 失败（ret=${AW_GZ_RET}）")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                        "${AW_404_GZ}.tmp" "${AW_404_GZ}")
file(REMOVE "${AW_404_GZ}.tmp")

idf_component_register(
    SRCS
        "src/http/HttpMessage.cc"
        "src/http/HttpParser.cc"
        "src/http/HttpSerializer.cc"
        "src/http/Url.cc"
        "src/http/MultipartReader.cc"
        "src/http/WsCodec.cc"
        "src/server/HttpResponse.cc"
        "src/server/HttpRequest.cc"
        "src/server/HttpHandler.cc"
        "src/server/HttpServer.cc"
        "src/server/WebSocket.cc"
        "src/server/Handshake.cc"
        "src/server/WebAuthentication.cc"
        "src/client/HttpProtocol.cc"
        "src/client/AsyncHttpClient.cc"
        "src/client/WsClient.cc"
    INCLUDE_DIRS
        "include"
    EMBED_TXTFILES
        "assets/aw_404.html.gz"
    REQUIRES
        "my-asynctcp"   # net::ITransport / net::ConnTransport
        "my-tls"        # net::TlsTransport
        "my-background" # 会话池空闲收缩任务投递 + 异步客户端回调调度
        "lwip"          # 高层客户端 DNS / getaddrinfo
        "mbedtls"
)
