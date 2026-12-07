// AsyncProgmemResponse.h
#ifndef ASYNCPROGMEMRESPONSE_H_
#define ASYNCPROGMEMRESPONSE_H_

#include "AsyncWebServerResponse.h"
#include <string>

class AsyncProgmemResponse : public AsyncWebServerResponse {
public:
    AsyncProgmemResponse(int code, const std::string& contentType,
                         const void* content, size_t len,
                         AwsTemplateProcessor callback = nullptr);
    bool sourceValid() const override { return content_ != nullptr; }

protected:
    void pump() override;

private:
    const void*  content_;
    size_t       offset_{0};   ///< 已经推给传输层的字节数（分片推进用）
};

#endif