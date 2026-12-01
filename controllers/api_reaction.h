#pragma once

#include <drogon/utils/coroutine.h>
#include <drogon/HttpController.h>

using namespace drogon;

namespace api
{
  class reactions : public drogon::HttpController<reactions>
  {
  public:
    METHOD_LIST_BEGIN;
    ADD_METHOD_TO(reactions::getReactions, "/api/videos/{1}/reactions", Get);
    ADD_METHOD_TO(reactions::postReaction, "/api/videos/{1}/reactions", Post, "AuthFilter");
    METHOD_LIST_END;

    drogon::Task<drogon::HttpResponsePtr>  getReactions(HttpRequestPtr req, std::string videoId);
    drogon::Task<drogon::HttpResponsePtr>  postReaction(HttpRequestPtr req, std::string videoId);
  };
}
