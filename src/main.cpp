#include "mht_packer_plugin.hpp"

#include <tc4/pluginsdk/pluginsdk.hpp>

#include <memory>

int main() {
    tc4::pluginsdk::PluginServer server(tc4::pluginsdk::PluginServerConfig{
        .id = "com.tc4linux.sample.mht",
        .displayName = "MHTML archives (sample)",
        .packer = std::make_shared<mht::MhtPackerPlugin>(),
    });
    return server.run();
}
