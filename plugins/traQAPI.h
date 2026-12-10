#pragma once

#include <drogon/plugins/Plugin.h>
#include <drogon/HttpController.h>
#include <drogon/HttpClient.h>
#include <json/json.h>
#include <expected>
#include <shared_mutex>
#include <chrono>
#include <atomic>

struct allStampsCacheEntry {
  Json::Value stamps;
  std::chrono::steady_clock::time_point timestamp;
};

struct stampImageCacheEntry {
  std::string imageRawData;
  std::string contentType;
  std::chrono::steady_clock::time_point timestamp;
  std::atomic<std::chrono::steady_clock::time_point> lastAccessed;

  stampImageCacheEntry(const std::string& data, const std::string& type, std::chrono::steady_clock::time_point ts, std::chrono::steady_clock::time_point lastAccessedTime)
    : imageRawData(std::move(data)), contentType(std::move(type)), timestamp(ts), lastAccessed(lastAccessedTime) {
  }
};

struct allChannelsCacheEntry {
  Json::Value channels;
  std::chrono::steady_clock::time_point timestamp;
  bool valid = false;
};

class traQAPI : public drogon::Plugin<traQAPI>
{
private:
  // キャッシュの有効期限は2週間とする
  constexpr static std::chrono::weeks cacheDuration{ 2 };
  // スタンプ画像のキャッシュサイズの上限(最大50MBまでキャッシュする)
  constexpr static int maxStampImageCacheSize = 50 * 1024 * 1024;

  std::string Token, BotAccessToken;
  std::string ApiUrl;
  std::string BotId;
  drogon::HttpClientPtr client;
  std::shared_mutex mutex;
  allStampsCacheEntry allStampsCache;
  allChannelsCacheEntry allChannelsCache;
  std::unordered_map<std::string, stampImageCacheEntry> stampImageCache;

  drogon::Task<drogon::HttpResponsePtr> getFromTraQAPI(
    const std::string& endpoint,
    const std::unordered_map<std::string, std::string>& params = {}
  );

  drogon::Task<drogon::HttpResponsePtr> postToTraQAPI(
    const std::string& endpoint,
    const std::unordered_map<std::string, std::string>& body = {},
    const bool isBot = false
  );

  drogon::Task<drogon::HttpResponsePtr> callTraQAPI(
    const drogon::HttpMethod method,
    const std::string& endpoint,
    const std::unordered_map<std::string, std::string>& params = {},
    const std::unordered_map<std::string, std::string>& body = {},
    const bool isBot = false
  );

public:
  traQAPI() {}
  /// This method must be called by drogon to initialize and start the plugin.
  /// It must be implemented by the user.
  void initAndStart(const Json::Value& config) override;

  drogon::Task<std::expected<Json::Value, drogon::HttpResponsePtr>> fetchAllStamps();
  drogon::Task<std::expected<std::pair<std::string, std::string>, drogon::HttpResponsePtr>> getStampImage(std::string id);
  drogon::Task<drogon::HttpResponsePtr> getChannels();
  drogon::Task<bool> channelExists(std::string_view channelId);
  drogon::Task<void> joinChannel(std::string_view channelId);
  drogon::Task<void> leaveChannel(std::string_view channelId);
  /// This method must be called by drogon to shutdown the plugin.
  /// It must be implemented by the user.
  void shutdown() override;
};
