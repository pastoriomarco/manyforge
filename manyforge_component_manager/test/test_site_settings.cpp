#include "manyforge_component_manager/site_settings.hpp"

#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace manyforge::component_manager {
namespace {

constexpr std::string_view kSample =
    R"({"schema":"manyforge.site.v2","device_addresses":{"lite6_main":"192.168.1.31"}})";

std::string Replace(std::string value, std::string_view before,
                    std::string_view after) {
  const auto position = value.find(before);
  EXPECT_NE(position, std::string::npos);
  if (position != std::string::npos)
    value.replace(position, before.size(), after);
  return value;
}

TEST(SiteSettings, PreservesDeviceAddresses) {
  const auto settings = ParseSiteSettings(kSample);
  const SiteSettings::DeviceAddresses expected{{"lite6_main", "192.168.1.31"}};
  EXPECT_EQ(settings.device_addresses(), expected);
  const auto hosts = ParseSiteSettings(
      R"({"schema":"manyforge.site.v2","device_addresses":{"a.b_c-9":"robot-1.local","v6":"fe80::1"}})");
  EXPECT_EQ(hosts.device_addresses().at("a.b_c-9"), "robot-1.local");
  EXPECT_EQ(hosts.device_addresses().at("v6"), "fe80::1");
}

TEST(SiteSettings, AllowsNoDeviceAddresses) {
  EXPECT_TRUE(ParseSiteSettings(
                  R"({"schema":"manyforge.site.v2","device_addresses":{}})")
                  .device_addresses()
                  .empty());
}

TEST(SiteSettings, DeviceAddressesAreOptionalForASimOnlyMachine) {
  const auto settings = ParseSiteSettings(R"({"schema":"manyforge.site.v2"})");
  EXPECT_TRUE(settings.device_addresses().empty());
  EXPECT_TRUE(settings.project_folders().empty());
  EXPECT_FALSE(ResolveSiteDeviceAddress(settings, "lite6_main").ok());
}

TEST(SiteSettings, CarriesAbsoluteProjectFoldersInFileOrder) {
  const auto settings = ParseSiteSettings(
      R"({"schema":"manyforge.site.v2","project_folders":["/home/op/cells","/data/projects"]})");
  EXPECT_EQ(settings.project_folders(),
            (std::vector<std::string>{"/home/op/cells", "/data/projects"}));
  EXPECT_TRUE(settings.device_addresses().empty());
  const auto both = ParseSiteSettings(
      R"({"schema":"manyforge.site.v2","device_addresses":{"lite6_main":"192.168.1.31"},"project_folders":[]})");
  EXPECT_EQ(both.device_addresses().at("lite6_main"), "192.168.1.31");
  EXPECT_TRUE(both.project_folders().empty());
}

TEST(SiteSettings, ModelFoldersAreSeparateFromProjects) {
  EXPECT_TRUE(ParseSiteSettings(kSample).model_folders().empty());
  const auto settings = ParseSiteSettings(
      R"({"schema":"manyforge.site.v4","project_folders":["/cells"],"model_folders":["/opt/models","/other models"]})");
  EXPECT_EQ(settings.project_folders(), (std::vector<std::string>{"/cells"}));
  EXPECT_EQ(settings.model_folders(), (std::vector<std::string>{"/opt/models", "/other models"}));
  for (const auto *value : {R"("bad")", "null", "[7]", R"([""])", R"(["relative"])", R"(["/a","/a"])"}) {
    const auto document = std::string(R"({"schema":"manyforge.site.v4","model_folders":)") + value + "}";
    EXPECT_THROW(static_cast<void>(ParseSiteSettings(document)), SiteSettingsError) << document;
  }
  EXPECT_THROW(static_cast<void>(ParseSiteSettings(
                   R"({"schema":"manyforge.site.v3","model_folders":[]})")), SiteSettingsError);
}

TEST(SiteSettings, RosIsVersionFourOnly) {
  EXPECT_NO_THROW(static_cast<void>(ParseSiteSettings(
      R"({"schema":"manyforge.site.v4","ros":{"middleware":"zenoh","domain_id":232,"discovery":"listed_hosts","hosts":["::1","other.example"],"interface":"eth0"}})")));
  EXPECT_NO_THROW(static_cast<void>(ParseSiteSettings(R"({"schema":"manyforge.site.v4","ros":{}})")));
  EXPECT_NO_THROW(static_cast<void>(ParseSiteSettings(
      R"({"schema":"manyforge.site.v4","ros":{"middleware":"cyclone_dds","discovery":"ros_default"}})")));
  EXPECT_NO_THROW(static_cast<void>(ParseSiteSettings(
      R"({"schema":"manyforge.site.v4","ros":{"middleware":"fast_dds","domain_id":0,"discovery":"this_host"}})")));
  const auto refused = [](const char *document, const char *path, core::ProblemKind kind) {
    try {
      static_cast<void>(ParseSiteSettings(document));
      ADD_FAILURE() << "expected SiteRosDiscoverySettingsError for " << document;
    } catch (const SiteRosDiscoverySettingsError &error) {
      EXPECT_EQ(error.problem().path, path) << document;
      EXPECT_EQ(error.problem().problem, kind) << document;
    }
  };
  refused(R"({"schema":"manyforge.site.v3","ros":{}})", "ros", core::ProblemKind::not_allowed);
  refused(R"({"schema":"manyforge.site.v4","ros":[]})", "ros", core::ProblemKind::wrong_type);
  refused(R"({"schema":"manyforge.site.v4","ros":{"peers":[]}})", "ros.peers",
          core::ProblemKind::unknown_member);
  refused(R"({"schema":"manyforge.site.v4","ros":{"middleware":"rmw_fastrtps_cpp"}})",
          "ros.middleware", core::ProblemKind::invalid_value);
  refused(R"({"schema":"manyforge.site.v4","ros":{"discovery":"subnet"}})", "ros.discovery",
          core::ProblemKind::invalid_value);
  refused(R"({"schema":"manyforge.site.v4","ros":{"domain_id":233}})", "ros.domain_id",
          core::ProblemKind::out_of_range);
  refused(R"({"schema":"manyforge.site.v4","ros":{"domain_id":"1"}})", "ros.domain_id",
          core::ProblemKind::wrong_type);
  refused(R"({"schema":"manyforge.site.v4","ros":{"hosts":["192.168.10.1"],"interface":"eth0"}})",
          "ros.hosts", core::ProblemKind::not_allowed);
  refused(R"({"schema":"manyforge.site.v4","ros":{"discovery":"ros_default","interface":"eth0"}})",
          "ros.interface", core::ProblemKind::not_allowed);
  refused(R"({"schema":"manyforge.site.v4","ros":{"discovery":"listed_hosts","interface":"eth0"}})",
          "ros.hosts", core::ProblemKind::missing);
  refused(R"({"schema":"manyforge.site.v4","ros":{"discovery":"listed_hosts","hosts":[],"interface":"eth0"}})",
          "ros.hosts", core::ProblemKind::invalid_value);
  refused(R"({"schema":"manyforge.site.v4","ros":{"discovery":"listed_hosts","hosts":["a","a"],"interface":"eth0"}})",
          "ros.hosts", core::ProblemKind::duplicate);
  refused(R"({"schema":"manyforge.site.v4","ros":{"discovery":"listed_hosts","hosts":["fe80::1"],"interface":"eth0"}})",
          "ros.hosts", core::ProblemKind::invalid_value);
  refused(R"({"schema":"manyforge.site.v4","ros":{"discovery":"listed_hosts","hosts":["192.168.10.1","name","2001:db8::1"],"interface":"eth0"}})",
          "ros.hosts", core::ProblemKind::invalid_value);
  refused(R"({"schema":"manyforge.site.v4","ros":{"discovery":"listed_hosts","hosts":["192.168.10.1"]}})",
          "ros.interface", core::ProblemKind::missing);
  refused(R"({"schema":"manyforge.site.v4","ros":{"discovery":"listed_hosts","hosts":["192.168.10.1"],"interface":"a/b"}})",
          "ros.interface", core::ProblemKind::invalid_value);
  // The replaced v3 section is not read any more.
  EXPECT_THROW(static_cast<void>(ParseSiteSettings(
      R"({"schema":"manyforge.site.v3","ros_discovery":{"allowed_peers":[]}})")),
               SiteSettingsError);
}

TEST(SiteSettings, ClientOriginsAreVersionThreeOnlyAndWellFormed) {
  // client-origin-cases:valid:begin (kept equal to tests/client_origin_cases.json)
  const std::vector<std::string> valid{
      "http://hmi.example:8080",
      "https://panel.local",
      "http://192.168.1.50:3000",
      "http://[fd00::1]:8443",
      "https://a.b:444",
      "http://a.b:81",
      "http://x",
      "http://localhost:3000",
      "http://[::1]",
      "http://[::ffff:1.2.3.4]:81",
      "http://1.2.3.4",
      "http://a-b.c1.example",
  };
  // client-origin-cases:valid:end
  // client-origin-cases:invalid:begin (kept equal to tests/client_origin_cases.json)
  const std::vector<std::string> invalid{
      "*",
      "",
      "hmi.example",
      "ftp://hmi.example",
      "http://hmi.example/",
      "http://hmi.example/path",
      "http://user@hmi.example",
      "http://HMI.example",
      "http://hmi.example:",
      "http://hmi.example:0",
      "http://hmi.example:65536",
      "http://hmi.example:080",
      "http://hmi.example:80",
      "https://hmi.example:443",
      "http://:8080",
      "http://[::1",
      "http://hmi.example?x=1",
      "http://hmi.example#x",
      "http://-hmi.example",
      "http://hmi.example:1:2",
      "null",
      "https://[:::]",
      "http://999.999.999.999",
      "http://1.2.3",
      "http://1.2.3.4.5",
      "http://01.2.3.4",
      "http://[fe80::1%eth0]",
      "http://[::g]",
      "http://[FD00::1]",
      "http://[]",
      "http://[abc]",
      "http://[1.2.3.4]",
      "http://[::1]x",
      "http://[::1]:",
      "http://[::1]:80",
      "http://a..b",
      "http://a.b.",
      "http://a_b.example",
      " http://hmi.example",
      "http://hmi.example ",
      "http://a.example,http://b.example",
  };
  // client-origin-cases:invalid:end
  const auto document = [](const std::string &entry) {
    return R"({"schema":"manyforge.site.v3","client_origins":[")" + entry + R"("]})";
  };
  for (const auto &entry : valid)
    EXPECT_NO_THROW(static_cast<void>(ParseSiteSettings(document(entry)))) << entry;
  for (const auto &entry : invalid)
    EXPECT_THROW(static_cast<void>(ParseSiteSettings(document(entry))),
                 SiteSettingsError)
        << entry;
  EXPECT_NO_THROW(static_cast<void>(ParseSiteSettings(
      R"({"schema":"manyforge.site.v3","client_origins":[]})")));
  EXPECT_THROW(static_cast<void>(ParseSiteSettings(
      R"({"schema":"manyforge.site.v2","client_origins":["http://hmi.example"]})")),
               SiteSettingsError);
  // An explicit null is a wrong type, not an absent member.
  EXPECT_THROW(static_cast<void>(ParseSiteSettings(
      R"({"schema":"manyforge.site.v3","client_origins":null})")),
               SiteSettingsError);
  EXPECT_THROW(static_cast<void>(ParseSiteSettings(
      R"({"schema":"manyforge.site.v3","client_origins":["http://a.example","http://a.example"]})")),
               SiteSettingsError);
  EXPECT_THROW(static_cast<void>(ParseSiteSettings(
      R"({"schema":"manyforge.site.v3","client_origins":"http://a.example"})")),
               SiteSettingsError);
  EXPECT_THROW(static_cast<void>(ParseSiteSettings(
      R"({"schema":"manyforge.site.v3","client_origins":[1]})")),
               SiteSettingsError);
}

TEST(SiteSettings, UnknownSchemaIsReportedBeforeDiscovery) {
  try {
    static_cast<void>(ParseSiteSettings(
        R"({"schema":"manyforge.site.v5","ros":{}})"));
    FAIL() << "expected SiteSettingsError";
  } catch (const SiteRosDiscoverySettingsError &) {
    FAIL() << "discovery was validated before the schema";
  } catch (const SiteSettingsError &error) {
    EXPECT_EQ(error.problem().path, "schema");
    EXPECT_EQ(error.problem().problem, core::ProblemKind::version_unsupported);
  }
}

TEST(SiteSettings, RejectsMalformedAndNonClosedShapes) {
  const std::string sample(kSample);
  const std::vector<std::string> invalid{
      "not: [valid",
      "[]",
      Replace(sample, "manyforge.site.v2", "manyforge.site.v5"),
      Replace(sample, "}}", R"(},"disk_max_percent":10})"),
      Replace(sample, "}}", R"(},"disk_always_free_bytes":-1})"),
      Replace(sample, "}}", R"(},"disk_always_free_bytes":9007199254740992})"),
      Replace(sample, "}}", R"(},"disk_machine_minimum_bytes":-1})"),
      Replace(sample, "}}", R"(},"disk_machine_minimum_bytes":true})"),
      Replace(sample, "}}", R"(},"core_dumps":true})"),
      Replace(sample, "}}", R"(},"core_dumps":{}})"),
      Replace(sample, "}}", R"(},"core_dumps":{"enabled":true}})"),
      Replace(sample, "}}", R"(},"core_dumps":{"max_bytes":1000}})"),
      Replace(sample, "}}", R"(},"core_dumps":{"enabled":1,"max_bytes":1000}})"),
      Replace(sample, "}}", R"(},"core_dumps":{"enabled":true,"max_bytes":0}})"),
      Replace(sample, "}}", R"(},"core_dumps":{"enabled":true,"max_bytes":-1}})"),
      Replace(sample, "}}", R"(},"core_dumps":{"enabled":true,"max_bytes":10.5}})"),
      Replace(sample, "}}", R"(},"core_dumps":{"enabled":true,"max_bytes":"1000"}})"),
      Replace(sample, "}}", R"(},"core_dumps":{"enabled":true,"max_bytes":9007199254740992}})"),
      Replace(sample, "}}", R"(},"core_dumps":{"enabled":true,"max_bytes":1000,"path":"/tmp"}})"),
      Replace(sample, R"("schema":"manyforge.site.v2",)", ""),
      Replace(sample, R"("schema":"manyforge.site.v2")", R"("schema":1)"),
      Replace(sample, "}}", R"(},"project_folders":"/data/projects"})"),
      Replace(sample, "}}", R"(},"project_folders":["relative/projects"]})"),
      Replace(sample, "}}", R"(},"project_folders":[""]})"),
      Replace(sample, "}}", R"(},"project_folders":[7]})"),
      Replace(sample, "}}", R"(},"project_folders":["/a","/a"]})"),
      Replace(sample, R"("schema":)", R"("unknown":0,"schema":)"),
      Replace(sample, R"("schema":)",
              R"("schema":"manyforge.site.v2","schema":)"),
      Replace(sample, R"({"lite6_main")",
              R"({"lite6_main":"192.168.1.30","lite6_main")"),
      Replace(sample, R"({"lite6_main":"192.168.1.31"})", "[]"),
      Replace(sample, R"({"lite6_main":"192.168.1.31"})", R"("192.168.1.31")"),
      Replace(sample, "lite6_main", "_lite6"),
      Replace(sample, "lite6_main", "lite6 main"),
      Replace(sample, R"("lite6_main")", R"("")"),
      Replace(sample, "lite6_main", std::string(129U, 'a')),
      // The Deployment's portable id: lower-case, starting with a letter.
      Replace(sample, "lite6_main", "Lite6_main"),
      Replace(sample, "lite6_main", "6lite_main"),
      Replace(sample, R"("192.168.1.31")", R"("")"),
      Replace(sample, R"("192.168.1.31")", "31"),
      Replace(sample, R"("192.168.1.31")", R"({"host":"192.168.1.31"})"),
      Replace(sample, "192.168.1.31", "192.168.1.31/24"),
      Replace(sample, "192.168.1.31", "robot host"),
      Replace(sample, "192.168.1.31", std::string(254U, 'a')),
  };
  for (const auto &bytes : invalid) {
    SCOPED_TRACE(bytes);
    EXPECT_THROW(static_cast<void>(ParseSiteSettings(bytes)),
                 SiteSettingsError);
  }
  EXPECT_NO_THROW(static_cast<void>(ParseSiteSettings(
      Replace(sample, "192.168.1.31", std::string(253U, 'a')))));
}

TEST(SiteSettings, AcceptsAndIgnoresTheDiskLimits) {
  const std::string sample(kSample);
  const auto settings = ParseSiteSettings(Replace(
      sample, "}}",
      R"(},"disk_always_free_bytes":0,"disk_machine_minimum_bytes":2000000000})"));
  EXPECT_EQ(settings.device_addresses().at("lite6_main"), "192.168.1.31");
  try {
    static_cast<void>(ParseSiteSettings(
        Replace(sample, "}}", R"(},"disk_max_percent":10})")));
    FAIL() << "disk_max_percent must be an unknown member";
  } catch (const SiteSettingsError &error) {
    EXPECT_EQ(error.problem().problem, core::ProblemKind::unknown_member);
  }
}

TEST(SiteSettings, CarriesTheCoreDumpLimitOnlyWhenEnabled) {
  const std::string sample(kSample);
  EXPECT_EQ(ParseSiteSettings(sample).core_dump_limit_bytes(), 0U);
  EXPECT_EQ(ParseSiteSettings(Replace(sample, "}}",
                                      R"(},"core_dumps":{"enabled":false,"max_bytes":1000}})"))
                .core_dump_limit_bytes(),
            0U);
  EXPECT_EQ(ParseSiteSettings(Replace(sample, "}}",
                                      R"(},"core_dumps":{"enabled":true,"max_bytes":1073741824}})"))
                .core_dump_limit_bytes(),
            1073741824U);
  EXPECT_EQ(ParseSiteSettings(Replace(sample, "}}",
                                      R"(},"core_dumps":{"enabled":true,"max_bytes":9007199254740991}})"))
                .core_dump_limit_bytes(),
            9007199254740991U);
  EXPECT_EQ(CoreDumpLimitBytesOfDocument(std::nullopt), 0U);
  EXPECT_EQ(CoreDumpLimitBytesOfDocument(Replace(
                sample, "}}", R"(},"core_dumps":{"enabled":true,"max_bytes":4096}})")),
            4096U);
}

TEST(SiteSettings, ReadsVersionOneWithoutDiskLimits) {
  const std::string version_one =
      Replace(std::string(kSample), "manyforge.site.v2", "manyforge.site.v1");
  EXPECT_EQ(ParseSiteSettings(version_one).device_addresses().at("lite6_main"),
            "192.168.1.31");
  try {
    static_cast<void>(ParseSiteSettings(
        Replace(version_one, "}}", R"(},"disk_always_free_bytes":0})")));
    FAIL() << "a manyforge.site.v1 file with a disk limit was accepted";
  } catch (const SiteSettingsError &error) {
    EXPECT_EQ(error.problem().path, "disk_always_free_bytes");
    EXPECT_EQ(error.problem().problem, core::ProblemKind::not_allowed);
  }
  EXPECT_THROW(static_cast<void>(ParseSiteSettings(Replace(
                   version_one, "}}",
                   R"(},"core_dumps":{"enabled":false,"max_bytes":1000}})"))),
               SiteSettingsError);
}

TEST(SiteSettings, NamesTheRefusedProjectFolderAsAPathKey) {
  try {
    static_cast<void>(ParseSiteSettings(Replace(
        std::string(kSample), "}}", R"(},"project_folders":["/a","/a"]})")));
    FAIL() << "a duplicate project folder was accepted";
  } catch (const SiteSettingsError &error) {
    EXPECT_EQ(error.problem().path, "site settings project_folders[/a]");
    EXPECT_EQ(error.problem().problem, core::ProblemKind::duplicate);
  }
}

TEST(SiteSettings, ResolvesOnlyConfiguredReferences) {
  const std::optional<SiteSettings> settings = ParseSiteSettings(kSample);
  const auto resolved = ResolveSiteDeviceAddress(settings, "lite6_main");
  ASSERT_TRUE(resolved.ok());
  EXPECT_EQ(resolved.value(), "192.168.1.31");

  const auto unknown = ResolveSiteDeviceAddress(settings, "lite6_spare");
  ASSERT_FALSE(unknown.ok());
  EXPECT_EQ(unknown.error().code, "site_device_address_ref_unknown");
  const auto *unknown_problem =
      core::DetailsOf<link::ErrorDetailsValidationProblemT>(unknown.error());
  ASSERT_NE(unknown_problem, nullptr);
  EXPECT_EQ(unknown_problem->problem->path, "device_address_ref");

  const auto unavailable = ResolveSiteDeviceAddress(std::nullopt, "lite6_main");
  ASSERT_FALSE(unavailable.ok());
  EXPECT_EQ(unavailable.error().code, "site_settings_unavailable");
  const auto *unavailable_problem =
      core::DetailsOf<link::ErrorDetailsValidationProblemT>(unavailable.error());
  ASSERT_NE(unavailable_problem, nullptr);
  EXPECT_EQ(unavailable_problem->problem->path, "device_address_ref");
}

} // namespace
} // namespace manyforge::component_manager
