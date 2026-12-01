#ifndef _OTA_H
#define _OTA_H

#include <functional>
#include <string>

class Ota {
public:
    static bool Upgrade(const std::string& firmware_url,
                        std::function<void(int progress, size_t speed)> callback);
    static void MarkCurrentVersionValid();
};

#endif  // _OTA_H
