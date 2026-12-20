#pragma once

#include "mht_archive.hpp"

#include <tc4/pluginsdk/packer_plugin.hpp>

#include <string>
#include <vector>

namespace mht {

// Writable packer plugin for MHTML (.mht, .mhtml) archives on tc4::pluginsdk::PluginServer.
class MhtPackerPlugin final : public tc4::pluginsdk::WritablePackerPlugin {
  public:
    explicit MhtPackerPlugin(Limits limits = {});

    [[nodiscard]] std::vector<std::string> extensions() const override;

    void listEntries(const std::string &archivePath,
                     const tc4::pluginsdk::ArchiveEntrySink &sink,
                     tc4::pluginsdk::HostServices &services) override;

    void extract(const std::string &archivePath,
                 const std::string &entryPath,
                 const std::string &destinationPath,
                 tc4::pluginsdk::HostServices &services) override;

    void pack(const std::string &archivePath,
              const std::vector<tc4::pluginsdk::PackInput> &files,
              const tc4::pluginsdk::PackerOptions &options,
              tc4::pluginsdk::HostServices &services) override;

  private:
    Limits limits_;
};

} // namespace mht
