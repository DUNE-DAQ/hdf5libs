/**
 * @file HDF5Backend_test.cxx Unit tests of the HDF5 backend for daqdatafilelibs, and of the
 * on-disk layout it writes (which must stay the one HDF5RawDataFile has always written)
 *
 * This is part of the DUNE DAQ Application Framework, copyright 2020.
 * Licensing/copyright details are in the COPYING file that you should have
 * received with this code.
 */

#include "hdf5libs/HDF5Backend.hpp"
#include "hdf5libs/HDF5RawDataFile.hpp"
#include "hdf5libs/Issues.hpp"

#include "daqdatafilelibs/BackendFactory.hpp"
#include "daqdatafilelibs/Issues.hpp"
#include "daqdatafilelibs/RawDataFileReader.hpp"
#include "daqdatafilelibs/RawDataFileWriter.hpp"
#include "daqdatafilelibs/Recovery.hpp"
#include "daqdatafilelibs/SourceIDGeoIDMapUtils.hpp"

#include "daqdataformats/Fragment.hpp"
#include "daqdataformats/TimeSlice.hpp"
#include "daqdataformats/TriggerRecord.hpp"
#include "detdataformats/DetID.hpp"
#include "detdataformats/GeoID.hpp"

#define BOOST_TEST_MODULE HDF5Backend_test // NOLINT

#include "boost/test/unit_test.hpp"

#include <highfive/H5File.hpp>
#include <nlohmann/json.hpp>

#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

using namespace dunedaq;
using namespace dunedaq::hdf5libs;
using daqdataformats::FragmentType;
using daqdataformats::RecordID;
using daqdataformats::SourceID;
using detdataformats::DetID;
using detdataformats::GeoID;
using daqdatafilelibs::FileMetadata;
using daqdatafilelibs::RawDataFileWriter;
using daqdatafilelibs::RecordType;

namespace {

constexpr size_t fragment_payload_size = 64;
const SourceID header_source_id(SourceID::Subsystem::kTRBuilder, 0);

// the fragments in every test record: SourceID, fragment type, subdetector
struct FragmentSpec
{
  SourceID source_id;
  FragmentType fragment_type;
  DetID::Subdetector subdetector;
};
const std::vector<FragmentSpec> test_fragments = {
  { SourceID(SourceID::Subsystem::kDetectorReadout, 0), FragmentType::kWIBEth, DetID::Subdetector::kHD_TPC },
  { SourceID(SourceID::Subsystem::kDetectorReadout, 1), FragmentType::kWIBEth, DetID::Subdetector::kHD_TPC },
  { SourceID(SourceID::Subsystem::kDetectorReadout, 2), FragmentType::kDAPHNE, DetID::Subdetector::kHD_PDS },
  { SourceID(SourceID::Subsystem::kTrigger, 0), FragmentType::kTriggerActivity, DetID::Subdetector::kDAQ },
};

std::string
make_test_dir(const std::string& test_name)
{
  auto dir =
    std::filesystem::temp_directory_path() / ("HDF5Backend_test_" + test_name + "_" + std::to_string(::getpid()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir.string();
}

std::unique_ptr<daqdataformats::Fragment>
make_fragment(const FragmentSpec& spec, uint64_t record_number, uint8_t fill) // NOLINT(build/unsigned)
{
  std::vector<char> payload(fragment_payload_size, static_cast<char>(fill));
  auto fragment = std::make_unique<daqdataformats::Fragment>(payload.data(), payload.size());
  fragment->set_trigger_number(record_number);
  fragment->set_sequence_number(0);
  fragment->set_run_number(42);
  fragment->set_element_id(spec.source_id);
  fragment->set_type(spec.fragment_type);
  fragment->set_detector_id(static_cast<uint16_t>(spec.subdetector)); // NOLINT(build/unsigned)
  return fragment;
}

daqdataformats::TriggerRecord
make_trigger_record(uint64_t trigger_number) // NOLINT(build/unsigned)
{
  std::vector<daqdataformats::ComponentRequest> requests;
  requests.reserve(test_fragments.size());
  for (auto const& spec : test_fragments) {
    requests.emplace_back(spec.source_id, 1000, 2000);
  }
  daqdataformats::TriggerRecordHeader header(requests);
  header.set_trigger_number(trigger_number);
  header.set_run_number(42);
  header.set_sequence_number(0);
  header.set_max_sequence_number(1);
  header.set_element_id(header_source_id);

  daqdataformats::TriggerRecord record(header);
  uint8_t fill = 1; // NOLINT(build/unsigned)
  for (auto const& spec : test_fragments) {
    record.add_fragment(make_fragment(spec, trigger_number, fill));
    ++fill;
  }
  return record;
}

daqdataformats::SourceIDGeoIDMap
make_geo_id_map()
{
  daqdataformats::SourceIDGeoIDMap geo_id_map;
  geo_id_map.add(test_fragments[0].source_id, GeoID(DetID::Subdetector::kHD_TPC, 1, 0, 0));
  geo_id_map.add(test_fragments[1].source_id, GeoID(DetID::Subdetector::kHD_TPC, 1, 0, 1));
  geo_id_map.add(test_fragments[2].source_id, GeoID(DetID::Subdetector::kHD_PDS, 2, 3, 4));
  // a SourceID that no record contains
  geo_id_map.add(SourceID(SourceID::Subsystem::kDetectorReadout, 99), GeoID(DetID::Subdetector::kHD_TPC, 9, 9, 9));
  return geo_id_map;
}

FileMetadata
make_metadata(RecordType record_type = RecordType::kTriggerRecord)
{
  FileMetadata metadata;
  metadata.run_number = 42;
  metadata.file_index = 3;
  metadata.application_name = "HDF5Backend_test";
  metadata.record_type = record_type;
  metadata.creation_timestamp_ms = 1700000000123;
  metadata.operational_environment = "unittest";
  metadata.offline_data_stream = "cosmics";
  metadata.run_is_for_test_purposes = true;
  return metadata;
}

std::set<std::string>
attribute_names(const HighFive::File& file)
{
  auto names = file.listAttributeNames();
  return { names.begin(), names.end() };
}

template<typename T>
T
read_attribute(const HighFive::File& file, const std::string& name)
{
  T value;
  file.getAttribute(name).read(value);
  return value;
}

// Lists source_id under one more fragment type in record 1's stored map, as older writers did
void
list_source_id_under_extra_type(const std::string& file_name, const SourceID& source_id, FragmentType extra_type)
{
  HDF5ReaderBackend reader(true);
  reader.open(file_name);
  const std::string path = reader.get_dataset_path(RecordID{ 1 }, source_id);
  auto group = reader.get_file().getGroup(path.substr(0, path.find('/', 1)));
  std::string map_string;
  group.getAttribute("fragment_type_source_id_map").read(map_string);
  auto json = nlohmann::json::parse(map_string);
  nlohmann::json json_source_id;
  json_source_id["subsys"] = static_cast<uint32_t>(source_id.subsystem); // NOLINT(build/unsigned)
  json_source_id["id"] = source_id.id;
  nlohmann::json entry;
  entry["fragment_type"] = static_cast<uint32_t>(extra_type); // NOLINT(build/unsigned)
  entry["sourceids"].push_back(json_source_id);
  json["map_entries"].push_back(entry);
  group.deleteAttribute("fragment_type_source_id_map");
  group.createAttribute("fragment_type_source_id_map", json.dump());
  reader.close();
}

} // namespace ""

BOOST_AUTO_TEST_SUITE(HDF5Backend_test)

BOOST_AUTO_TEST_CASE(RoundTripThroughPlugin)
{
  const auto dir = make_test_dir("RoundTripThroughPlugin");
  const std::string file_name = dir + "/run42.hdf5";
  const auto geo_id_map = make_geo_id_map();

  daqdatafilelibs::FileStats written_stats;
  {
    auto writer = daqdatafilelibs::create_raw_data_file(file_name, make_metadata(), geo_id_map);
    BOOST_REQUIRE(std::filesystem::exists(file_name + ".writing"));
    writer->write(make_trigger_record(1));
    writer->write(make_trigger_record(2));
    BOOST_REQUIRE_THROW(writer->write(make_trigger_record(2)), daqdatafilelibs::RecordAlreadyExists);
    writer->close();
    written_stats = writer->get_metadata().stats;
  }
  BOOST_REQUIRE(std::filesystem::exists(file_name));
  BOOST_REQUIRE(!std::filesystem::exists(file_name + ".writing"));
  BOOST_REQUIRE(written_stats.recorded_size > 0);

  auto reader = daqdatafilelibs::open_raw_data_file(file_name);
  BOOST_REQUIRE(dynamic_cast<HDF5ReaderBackend*>(&reader->get_backend()) != nullptr); // NOLINT(runtime/rtti)

  auto const& metadata = reader->get_metadata();
  auto expected = make_metadata();
  BOOST_REQUIRE_EQUAL(metadata.run_number, expected.run_number);
  BOOST_REQUIRE_EQUAL(metadata.file_index, expected.file_index);
  BOOST_REQUIRE_EQUAL(metadata.application_name, expected.application_name);
  BOOST_REQUIRE(metadata.record_type == RecordType::kTriggerRecord);
  BOOST_REQUIRE_EQUAL(metadata.creation_timestamp_ms, expected.creation_timestamp_ms);
  BOOST_REQUIRE(metadata.closing_timestamp_ms >= metadata.creation_timestamp_ms);
  BOOST_REQUIRE_EQUAL(metadata.operational_environment, expected.operational_environment);
  BOOST_REQUIRE_EQUAL(metadata.offline_data_stream, expected.offline_data_stream);
  BOOST_REQUIRE(metadata.run_is_for_test_purposes);
  BOOST_REQUIRE_EQUAL(metadata.compression_level, 0);
  BOOST_REQUIRE_EQUAL(metadata.layout_version, HDF5FileLayout::s_file_layout_version);
  BOOST_REQUIRE(metadata.stats == written_stats);

  BOOST_REQUIRE(reader->get_geo_id_map() == geo_id_map);
  BOOST_REQUIRE((reader->get_record_ids() == std::set<RecordID>{ RecordID{ 1 }, RecordID{ 2 } }));

  auto const& index = reader->get_record_index(RecordID{ 2 });
  BOOST_REQUIRE_EQUAL(index.get_header_source_id(), header_source_id);
  BOOST_REQUIRE_EQUAL(index.get_fragments().size(), test_fragments.size());
  for (auto const& spec : test_fragments) {
    auto info = index.get_fragment_info(spec.source_id);
    BOOST_REQUIRE(info.has_value());
    BOOST_REQUIRE(info->fragment_type == spec.fragment_type);
    BOOST_REQUIRE(info->subdetector == spec.subdetector);
  }

  // the record comes back byte for byte
  auto original = make_trigger_record(2);
  auto record = reader->get_trigger_record(RecordID{ 2 });
  BOOST_REQUIRE_EQUAL(record.get_header_ref().get_total_size_bytes(), original.get_header_ref().get_total_size_bytes());
  BOOST_REQUIRE_EQUAL(std::memcmp(record.get_header_ref().get_storage_location(),
                                  original.get_header_ref().get_storage_location(),
                                  original.get_header_ref().get_total_size_bytes()),
                      0);
  BOOST_REQUIRE_EQUAL(record.get_fragments_ref().size(), test_fragments.size());
  for (auto const& spec : test_fragments) {
    auto fragment = reader->get_fragment(RecordID{ 2 }, spec.source_id);
    BOOST_REQUIRE_EQUAL(fragment->get_element_id(), spec.source_id);
    BOOST_REQUIRE_EQUAL(fragment->get_size(), sizeof(daqdataformats::FragmentHeader) + fragment_payload_size);
  }

  // per-record GeoIDs are only those of fragments in the record
  BOOST_REQUIRE_EQUAL(reader->get_geo_ids(RecordID{ 1 }).size(), 3);

  reader->close();
  std::filesystem::remove_all(dir);
}

BOOST_AUTO_TEST_CASE(TimeSliceRoundTrip)
{
  const auto dir = make_test_dir("TimeSliceRoundTrip");
  const std::string file_name = dir + "/tp.hdf5";
  {
    auto writer = daqdatafilelibs::create_raw_data_file(
      file_name, make_metadata(RecordType::kTimeSlice), daqdataformats::SourceIDGeoIDMap());
    daqdataformats::TimeSliceHeader header;
    header.timeslice_number = 7;
    header.run_number = 42;
    header.element_id = SourceID(SourceID::Subsystem::kTRBuilder, 1);
    daqdataformats::TimeSlice timeslice(header);
    timeslice.add_fragment(make_fragment(test_fragments[3], 7, 9));
    writer->write(timeslice);
    BOOST_REQUIRE_THROW(writer->write(make_trigger_record(1)), daqdatafilelibs::RecordTypeMismatch);
    writer->close();
  }

  HighFive::File file(file_name, HighFive::File::ReadOnly);
  BOOST_REQUIRE(file.exist("/TimeSlice000007/RawData/" + SourceID(SourceID::Subsystem::kTRBuilder, 1).to_string() +
                           "_TimeSliceHeader"));

  auto reader = daqdatafilelibs::open_raw_data_file(file_name);
  BOOST_REQUIRE(reader->get_record_type() == RecordType::kTimeSlice);
  auto timeslice = reader->get_timeslice(RecordID{ 7 });
  BOOST_REQUIRE_EQUAL(timeslice.get_header().timeslice_number, 7);
  BOOST_REQUIRE_EQUAL(timeslice.get_fragments_ref().size(), 1);
  BOOST_REQUIRE_THROW(reader->get_trigger_record(RecordID{ 7 }), daqdatafilelibs::RecordTypeMismatch);
  reader->close();
  std::filesystem::remove_all(dir);
}

// The layout written by the backend, spelled out: group and dataset names, attribute names and types,
// exactly as HDF5RawDataFile wrote them before it was built on the backend.
BOOST_AUTO_TEST_CASE(OnDiskLayout)
{
  const auto dir = make_test_dir("OnDiskLayout");
  const std::string file_name = dir + "/layout.hdf5";
  {
    auto writer = daqdatafilelibs::create_raw_data_file(file_name, make_metadata(), make_geo_id_map());
    writer->write(make_trigger_record(1));
    writer->close();
  }

  HighFive::File file(file_name, HighFive::File::ReadOnly);
  BOOST_REQUIRE((attribute_names(file) == std::set<std::string>{ "run_number",
                                                                 "file_index",
                                                                 "creation_timestamp",
                                                                 "application_name",
                                                                 "filelayout_params",
                                                                 "filelayout_version",
                                                                 "source_id_geo_id_map",
                                                                 "record_type",
                                                                 "compression_level",
                                                                 "operational_environment",
                                                                 "offline_data_stream",
                                                                 "run_was_for_test_purposes",
                                                                 "recorded_size",
                                                                 "uncompressed_raw_data_size",
                                                                 "total_file_size",
                                                                 "closing_timestamp" }));
  // NOLINTNEXTLINE(build/unsigned)
  BOOST_REQUIRE(file.getAttribute("run_number").getDataType() == HighFive::create_datatype<uint32_t>());
  BOOST_REQUIRE(file.getAttribute("creation_timestamp").getDataType() == HighFive::create_datatype<size_t>());
  BOOST_REQUIRE(file.getAttribute("closing_timestamp").getDataType() == HighFive::create_datatype<size_t>());
  BOOST_REQUIRE(file.getAttribute("compression_level").getDataType() == HighFive::create_datatype<unsigned>());
  BOOST_REQUIRE_EQUAL(read_attribute<uint32_t>(file, "filelayout_version"), // NOLINT(build/unsigned)
                      HDF5FileLayout::s_file_layout_version);
  BOOST_REQUIRE_EQUAL(read_attribute<std::string>(file, "record_type"), "TriggerRecord");
  BOOST_REQUIRE_EQUAL(read_attribute<std::string>(file, "run_was_for_test_purposes"), "true");
  BOOST_REQUIRE_EQUAL(read_attribute<size_t>(file, "creation_timestamp"), 1700000000123);

  const std::string record_group = "/TriggerRecord000001.0000";
  BOOST_REQUIRE(file.exist(record_group + "/RawData/" + header_source_id.to_string() + "_TriggerRecordHeader"));
  for (auto const& spec : test_fragments) {
    const std::string fragment_path = record_group + "/RawData/" + spec.source_id.to_string() + "_" +
                                      daqdataformats::fragment_type_to_string(spec.fragment_type);
    BOOST_REQUIRE(file.exist(fragment_path));
    // from layout version 8 on, the fragment's header is an attribute and the dataset holds the payload
    auto fragment_header =
      file.getDataSet(fragment_path).getAttribute(HDF5FileLayout::s_fragment_header_attribute_name);
    BOOST_REQUIRE_EQUAL(fragment_header.getSpace().getElementCount(), sizeof(daqdataformats::FragmentHeader));
  }
  BOOST_REQUIRE(!file.getDataSet(record_group + "/RawData/" + header_source_id.to_string() + "_TriggerRecordHeader")
                   .hasAttribute(HDF5FileLayout::s_fragment_header_attribute_name));
  auto group = file.getGroup(record_group);
  auto group_attribute_names = group.listAttributeNames();
  BOOST_REQUIRE(
    (std::set<std::string>(group_attribute_names.begin(), group_attribute_names.end()) ==
     std::set<std::string>{
       "record_header_source_id", "source_id_path_map", "fragment_type_source_id_map", "subdetector_source_id_map" }));
  std::filesystem::remove_all(dir);
}

// The facade's original writing constructor writes the same file as the backend, minus the
// run-context attributes (which its callers write themselves, if at all)
BOOST_AUTO_TEST_CASE(FacadeWritesTheSameLayout)
{
  const auto dir = make_test_dir("FacadeWritesTheSameLayout");
  const std::string facade_name = dir + "/facade.hdf5";
  const std::string backend_name = dir + "/backend.hdf5";
  const auto geo_id_map = make_geo_id_map();

  {
    HDF5RawDataFile facade(facade_name,
                           42,
                           3,
                           "HDF5Backend_test",
                           default_file_layout_parameters(RecordType::kTriggerRecord),
                           daqdatafilelibs::geo_id_map_to_encoded(geo_id_map));
    facade.write(make_trigger_record(1));
    facade.close();
  }
  {
    HDF5WriterOptions options;
    options.write_run_context_attributes = false;
    RawDataFileWriter writer(std::make_unique<HDF5WriterBackend>(options), backend_name, make_metadata(), geo_id_map);
    writer.write(make_trigger_record(1));
    writer.close();
  }

  HDF5RawDataFile facade_file(facade_name);
  HDF5RawDataFile backend_file(backend_name);
  auto facade_attributes = facade_file.get_attribute_names();
  auto backend_attributes = backend_file.get_attribute_names();
  BOOST_REQUIRE((std::set<std::string>(facade_attributes.begin(), facade_attributes.end()) ==
                 std::set<std::string>(backend_attributes.begin(), backend_attributes.end())));
  BOOST_REQUIRE(facade_file.get_dataset_paths() == backend_file.get_dataset_paths());
  for (auto const& name : { "filelayout_params", "source_id_geo_id_map", "record_type", "application_name" }) {
    BOOST_REQUIRE_EQUAL(facade_file.get_attribute<std::string>(name), backend_file.get_attribute<std::string>(name));
  }
  BOOST_REQUIRE_EQUAL(facade_file.get_recorded_size(), backend_file.get_recorded_size());
  std::filesystem::remove_all(dir);
}

BOOST_AUTO_TEST_CASE(FacadeKeepsOldSemantics)
{
  const auto dir = make_test_dir("FacadeKeepsOldSemantics");
  const std::string file_name = dir + "/semantics.hdf5";
  {
    auto writer = daqdatafilelibs::create_raw_data_file(file_name, make_metadata(), make_geo_id_map());
    writer->write(make_trigger_record(1));
    writer->close();
  }

  HDF5RawDataFile file(file_name);
  const HDF5RawDataFile::record_id_t rid{ 1, 0 };

  // the record header's SourceID counts as one of the record's SourceIDs, and as one of its subsystem's
  BOOST_REQUIRE_EQUAL(file.get_source_ids(rid).size(), test_fragments.size() + 1);
  BOOST_REQUIRE_EQUAL(file.get_fragment_source_ids(rid).size(), test_fragments.size());
  BOOST_REQUIRE_EQUAL(file.get_source_ids_for_subsystem(rid, SourceID::Subsystem::kTRBuilder).size(), 1);
  BOOST_REQUIRE_EQUAL(file.get_source_ids_for_subsystem(rid, SourceID::Subsystem::kDetectorReadout).size(), 3);
  BOOST_REQUIRE_EQUAL(file.get_source_ids_for_fragment_type(rid, FragmentType::kWIBEth).size(), 2);
  BOOST_REQUIRE_EQUAL(file.get_source_ids_for_subdetector(rid, DetID::Subdetector::kHD_PDS).size(), 1);
  BOOST_REQUIRE_EQUAL(file.get_source_ids_for_fragtype_and_subdetector(rid, "WIBEth", "HD_TPC").size(), 2);

  // GeoIDs: the whole map at file level; per record, only fragments in the record
  BOOST_REQUIRE_EQUAL(file.get_all_geo_ids().size(), 4);
  BOOST_REQUIRE_EQUAL(file.get_geo_ids(rid).size(), 3);
  BOOST_REQUIRE_EQUAL(file.get_geo_ids_for_subdetector(rid, DetID::Subdetector::kHD_TPC).size(), 2);
  const auto geo_id = GeoID(DetID::Subdetector::kHD_PDS, 2, 3, 4).encode();
  BOOST_REQUIRE_EQUAL(file.get_source_id_for_geo_id(rid, geo_id), test_fragments[2].source_id);
  BOOST_REQUIRE_EQUAL(file.get_frag_ptr(rid, geo_id)->get_element_id(), test_fragments[2].source_id);

  // the old error types
  BOOST_REQUIRE_THROW(file.get_frag_ptr(rid, SourceID(SourceID::Subsystem::kTrigger, 77)), SourceIDNotFound);
  BOOST_REQUIRE_THROW(file.get_trh_ptr(5, 0), RecordIDNotFound);
  BOOST_REQUIRE_THROW(file.get_all_timeslice_ids(), WrongRecordTypeRequested);

  auto record = file.get_trigger_record(rid);
  BOOST_REQUIRE_EQUAL(record.get_fragments_ref().size(), test_fragments.size());
  file.close();
  std::filesystem::remove_all(dir);
}

// Only top-level groups named exactly <prefix><digits>[.<digits>] are records; other groups that
// merely contain the prefix, or look like records but aren't, are ignored
BOOST_AUTO_TEST_CASE(OnlyWellFormedRecordNamesAreRecords)
{
  const auto dir = make_test_dir("OnlyWellFormedRecordNamesAreRecords");
  const std::string file_name = dir + "/names.hdf5";
  {
    auto writer = daqdatafilelibs::create_raw_data_file(file_name, make_metadata(), make_geo_id_map());
    writer->write(make_trigger_record(1));
    writer->write(make_trigger_record(2));
    writer->close();
  }
  {
    HighFive::File file(file_name, HighFive::File::ReadWrite);
    for (auto const& name : { "backupTriggerRecord000003",
                              "TriggerRecord",
                              "TriggerRecord00000x",
                              "TriggerRecord000004.",
                              "TriggerRecord000005.0000extra",
                              "TriggerRecord+00006",
                              "TriggerRecord 000007" }) {
      file.createGroup(name);
    }
  }

  auto reader = daqdatafilelibs::open_raw_data_file(file_name);
  BOOST_REQUIRE((reader->get_record_ids() == std::set<RecordID>{ RecordID{ 1 }, RecordID{ 2 } }));
  BOOST_REQUIRE_EQUAL(reader->get_trigger_record(RecordID{ 2 }).get_fragments_ref().size(), test_fragments.size());
  reader->close();
  std::filesystem::remove_all(dir);
}

// A file whose stored map lists a GeoID under two SourceIDs (possible only in stored data; building
// such a map is rejected): the facade still answers with the first SourceID, as in earlier releases
BOOST_AUTO_TEST_CASE(FacadeKeepsFirstMatchForSharedGeoID)
{
  const auto dir = make_test_dir("FacadeKeepsFirstMatchForSharedGeoID");
  const std::string file_name = dir + "/shared.hdf5";
  const GeoID shared(DetID::Subdetector::kHD_TPC, 1, 0, 0); // test_fragments[0]'s GeoID
  auto encoded = daqdatafilelibs::geo_id_map_to_encoded(make_geo_id_map());
  encoded[test_fragments[1].source_id].push_back(shared.encode());
  {
    auto writer = daqdatafilelibs::create_raw_data_file(
      file_name, make_metadata(), daqdatafilelibs::geo_id_map_from_encoded(encoded));
    writer->write(make_trigger_record(1));
    writer->close();
  }

  HDF5RawDataFile file(file_name);
  const HDF5RawDataFile::record_id_t rid{ 1, 0 };
  BOOST_REQUIRE_EQUAL(file.get_source_id_for_geo_id(rid, shared.encode()), test_fragments[0].source_id);
  BOOST_REQUIRE_EQUAL(file.get_frag_ptr(rid, shared.encode())->get_element_id(), test_fragments[0].source_id);
  file.close();

  // the format-independent reader reads the file too, but gives no single SourceID for that GeoID
  auto reader = daqdatafilelibs::open_raw_data_file(file_name);
  BOOST_REQUIRE(!reader->get_geo_id_map().get_source_id(shared).has_value());
  BOOST_REQUIRE_EQUAL(daqdatafilelibs::get_source_ids(reader->get_geo_id_map(), shared).size(), 2);
  reader->close();
  std::filesystem::remove_all(dir);
}

// Older writers stored one path per SourceID, so a file where two fragments of a record share a
// SourceID (e.g. trgtools' process_tpstream before rdf-09) lists that SourceID under both fragment
// types but has only one path for it. The reader keeps that fragment, with the type in its path,
// and warns (once per file) instead of picking a type at random
BOOST_AUTO_TEST_CASE(SourceIDListedForTwoFragmentTypes)
{
  const auto dir = make_test_dir("SourceIDListedForTwoFragmentTypes");
  const std::string file_name = dir + "/shared_source_id.hdf5";
  const auto& shared = test_fragments[3]; // a Trigger_Activity fragment
  {
    auto writer = daqdatafilelibs::create_raw_data_file(file_name, make_metadata(), make_geo_id_map());
    writer->write(make_trigger_record(1));
    writer->close();
  }
  list_source_id_under_extra_type(file_name, shared.source_id, FragmentType::kTriggerPrimitive);

  auto reader = daqdatafilelibs::open_raw_data_file(file_name);
  const auto& index = reader->get_record_index(RecordID{ 1 });
  BOOST_REQUIRE_EQUAL(index.get_fragments().size(), test_fragments.size());
  BOOST_REQUIRE(index.get_fragments().at(shared.source_id).fragment_type == shared.fragment_type);
  BOOST_REQUIRE(reader->get_fragment(RecordID{ 1 }, shared.source_id)->get_fragment_type() == shared.fragment_type);
  reader->close();
  std::filesystem::remove_all(dir);
}

// A fragment type name can end another type's name (WIB ends ProtoWIB, Trigger_Primitive ends
// FW_Trigger_Primitive): the type in the dataset path is matched whole, not as a suffix
BOOST_AUTO_TEST_CASE(TypeNameEndingAnotherTypeName)
{
  const auto dir = make_test_dir("TypeNameEndingAnotherTypeName");
  const std::string file_name = dir + "/protowib.hdf5";
  const FragmentSpec spec{ SourceID(SourceID::Subsystem::kDetectorReadout, 5),
                           FragmentType::kProtoWIB,
                           DetID::Subdetector::kHD_TPC };
  {
    auto writer = daqdatafilelibs::create_raw_data_file(file_name, make_metadata(), daqdataformats::SourceIDGeoIDMap());
    std::vector<daqdataformats::ComponentRequest> requests;
    requests.emplace_back(spec.source_id, 1000, 2000);
    daqdataformats::TriggerRecordHeader header(requests);
    header.set_trigger_number(1);
    header.set_run_number(42);
    header.set_sequence_number(0);
    header.set_max_sequence_number(1);
    header.set_element_id(header_source_id);
    daqdataformats::TriggerRecord record(header);
    record.add_fragment(make_fragment(spec, 1, 1));
    writer->write(record);
    writer->close();
  }
  list_source_id_under_extra_type(file_name, spec.source_id, FragmentType::kWIB);

  auto reader = daqdatafilelibs::open_raw_data_file(file_name);
  auto const& index = reader->get_record_index(RecordID{ 1 });
  BOOST_REQUIRE(index.get_fragments().at(spec.source_id).fragment_type == FragmentType::kProtoWIB);
  reader->close();
  std::filesystem::remove_all(dir);
}

// An HDF5 writer backend whose first write_record() for record 2 stores only the record header (a
// record group with its header dataset and maps) and then throws, as a failure in the middle of a
// record would
class PartlyWritingHDF5WriterBackend : public HDF5WriterBackend
{
public:
  void write_record(const daqdatafilelibs::RecordIndex& index,
                    const daqdatafilelibs::BlobView& header,
                    const std::vector<daqdatafilelibs::BlobView>& fragments) override
  {
    if (m_failed || index.get_record_id().number != 2) {
      HDF5WriterBackend::write_record(index, header, fragments);
      return;
    }
    m_failed = true;
    HDF5WriterBackend::write_record(index, header, {});
    throw std::runtime_error("simulated failure in the middle of a record");
  }

private:
  bool m_failed{ false };
};

BOOST_AUTO_TEST_CASE(FailedWriteIsRemoved)
{
  const auto dir = make_test_dir("FailedWriteIsRemoved");
  const std::string file_name = dir + "/failed_write.hdf5";
  {
    RawDataFileWriter writer(
      std::make_unique<PartlyWritingHDF5WriterBackend>(), file_name, make_metadata(), make_geo_id_map());
    writer.write(make_trigger_record(1));
    const auto stats_before = writer.get_stats();

    BOOST_REQUIRE_THROW(writer.write(make_trigger_record(2)), daqdatafilelibs::FileWriteFailed);
    BOOST_REQUIRE(!writer.contains(RecordID{ 2 }));
    BOOST_REQUIRE_EQUAL(writer.get_stats().recorded_size, stats_before.recorded_size);
    BOOST_REQUIRE_EQUAL(writer.get_stats().uncompressed_raw_data_size, stats_before.uncompressed_raw_data_size);

    // the retry succeeds
    writer.write(make_trigger_record(2));
    writer.close();
  }

  auto reader = daqdatafilelibs::open_raw_data_file(file_name);
  BOOST_REQUIRE_EQUAL(reader->get_record_ids().size(), 2);
  BOOST_REQUIRE_EQUAL(reader->get_trigger_record(RecordID{ 2 }).get_fragments_ref().size(), test_fragments.size());
  reader->close();
  std::filesystem::remove_all(dir);
}

BOOST_AUTO_TEST_CASE(NeverReusesAnExistingFile)
{
  const auto dir = make_test_dir("NeverReusesAnExistingFile");
  const std::string file_name = dir + "/existing.hdf5";
  {
    HighFive::File stale(file_name + ".writing", HighFive::File::Create);
    stale.createAttribute("marker", std::string("stale"));
  }
  BOOST_REQUIRE_THROW(daqdatafilelibs::create_raw_data_file(file_name, make_metadata(), make_geo_id_map()),
                      daqdatafilelibs::FileOpenFailed);

  // nor an existing file with the final name, without an in-progress suffix
  BOOST_REQUIRE_THROW(
    (void)RawDataFileWriter(std::make_unique<HDF5WriterBackend>(), file_name + ".writing", make_metadata(), {}, ""),
    daqdatafilelibs::FileOpenFailed);

  // and the backend on its own refuses one too
  HDF5WriterBackend backend;
  BOOST_REQUIRE_THROW(backend.open(file_name + ".writing", make_metadata(), {}), std::exception);

  HighFive::File stale(file_name + ".writing", HighFive::File::ReadOnly);
  BOOST_REQUIRE_EQUAL(read_attribute<std::string>(stale, "marker"), "stale");
  std::filesystem::remove_all(dir);
}

BOOST_AUTO_TEST_CASE(LayoutMustMatchRecordType)
{
  const auto dir = make_test_dir("LayoutMustMatchRecordType");
  HDF5WriterOptions options;
  options.file_layout_parameters = default_file_layout_parameters(RecordType::kTimeSlice);
  BOOST_REQUIRE_THROW(
    (void)RawDataFileWriter(std::make_unique<HDF5WriterBackend>(options), dir + "/mismatch.hdf5", make_metadata(), {}),
    daqdatafilelibs::FileOpenFailed);
  BOOST_REQUIRE(!std::filesystem::exists(dir + "/mismatch.hdf5.writing"));
  std::filesystem::remove_all(dir);
}

namespace {
// An HDF5 file as a crashed writer leaves it: records written, but no closing attributes and still
// named "<name>.writing". Returns the stats a normal close stored.
daqdatafilelibs::FileStats
make_unfinished_hdf5_file(const std::string& file_name, unsigned compression_level) // NOLINT(build/unsigned)
{
  auto metadata = make_metadata();
  metadata.compression_level = compression_level;
  daqdatafilelibs::FileStats stats;
  {
    auto writer = daqdatafilelibs::create_raw_data_file(file_name, metadata, make_geo_id_map());
    writer->write(make_trigger_record(1));
    writer->write(make_trigger_record(2));
    writer->close();
    stats = writer->get_metadata().stats;
  }
  {
    HighFive::File file(file_name, HighFive::File::ReadWrite);
    for (auto const& name : { "recorded_size", "uncompressed_raw_data_size", "total_file_size", "closing_timestamp" }) {
      file.deleteAttribute(name);
    }
  }
  std::filesystem::rename(file_name, file_name + ".writing");
  return stats;
}
} // namespace ""

// Recovery recalculates the stats as close() counts them, compressed sizes included
BOOST_AUTO_TEST_CASE(RecoverCompressedFile)
{
  const auto dir = make_test_dir("RecoverCompressedFile");
  const std::string file_name = dir + "/recover.hdf5";
  auto expected = make_unfinished_hdf5_file(file_name, 6);
  BOOST_REQUIRE(expected.recorded_size < expected.uncompressed_raw_data_size); // the data did compress

  auto report = daqdatafilelibs::recover_raw_data_file(file_name + ".writing", true);
  BOOST_REQUIRE(report.applied && report.renamed);
  BOOST_REQUIRE_EQUAL(report.scan.readable_records, 2);
  BOOST_REQUIRE_EQUAL(report.scan.unreadable_records, 0);
  BOOST_REQUIRE(!std::filesystem::exists(file_name + ".writing"));

  {
    HighFive::File file(file_name, HighFive::File::ReadOnly);
    BOOST_REQUIRE_EQUAL(read_attribute<size_t>(file, "recorded_size"), expected.recorded_size);
    BOOST_REQUIRE_EQUAL(read_attribute<size_t>(file, "uncompressed_raw_data_size"),
                        expected.uncompressed_raw_data_size);
    BOOST_REQUIRE(read_attribute<size_t>(file, "total_file_size") > 0);
    BOOST_REQUIRE(file.getAttribute("closing_timestamp").getDataType() == HighFive::create_datatype<size_t>());
    BOOST_REQUIRE(file.getAttribute("file_recovery_timestamp").getDataType() == HighFive::create_datatype<int64_t>());
  }
  auto reader = daqdatafilelibs::open_raw_data_file(file_name);
  BOOST_REQUIRE_EQUAL(reader->get_metadata().closing_timestamp_ms, report.scan.last_modified_ms);
  BOOST_REQUIRE(reader->get_metadata().recovery_timestamp_ms > 0);
  BOOST_REQUIRE_EQUAL(reader->get_trigger_record(RecordID{ 2 }).get_fragments_ref().size(), test_fragments.size());
  reader->close();

  // nothing left to do
  BOOST_REQUIRE(daqdatafilelibs::recover_raw_data_file(file_name, true).changes.empty());
  std::filesystem::remove_all(dir);
}

BOOST_AUTO_TEST_CASE(RecoveryDryRunChangesNothing)
{
  const auto dir = make_test_dir("RecoveryDryRunChangesNothing");
  const std::string file_name = dir + "/dry.hdf5";
  make_unfinished_hdf5_file(file_name, 0);

  auto report = daqdatafilelibs::recover_raw_data_file(file_name + ".writing", false);
  BOOST_REQUIRE(!report.applied && !report.changes.empty());
  HighFive::File file(file_name + ".writing", HighFive::File::ReadOnly);
  BOOST_REQUIRE(!file.hasAttribute("closing_timestamp") && !file.hasAttribute("file_recovery_timestamp"));
  BOOST_REQUIRE(!std::filesystem::exists(file_name));
  std::filesystem::remove_all(dir);
}

// A record with a dataset that can't be read is reported, and only its readable parts are counted
BOOST_AUTO_TEST_CASE(RecoveryWithAnUnreadableFragment)
{
  const auto dir = make_test_dir("RecoveryWithAnUnreadableFragment");
  const std::string file_name = dir + "/partial.hdf5";
  auto full = make_unfinished_hdf5_file(file_name, 0);
  size_t lost = 0;
  {
    HDF5ReaderBackend reader(true);
    reader.open(file_name + ".writing");
    const std::string path = reader.get_dataset_path(RecordID{ 2 }, test_fragments[1].source_id);
    auto& file = reader.get_file();
    // the dataset and its fragment header attribute, which the writer counts too
    lost = file.getDataSet(path).getStorageSize() + sizeof(daqdataformats::FragmentHeader);
    auto slash = path.rfind('/');
    file.getGroup(path.substr(0, slash)).unlink(path.substr(slash + 1));
    reader.close();
  }

  auto report = daqdatafilelibs::recover_raw_data_file(file_name + ".writing", false);
  BOOST_REQUIRE_EQUAL(report.scan.readable_records, 1);
  BOOST_REQUIRE_EQUAL(report.scan.unreadable_records, 1);
  BOOST_REQUIRE_EQUAL(report.scan.calculated_stats.recorded_size, full.recorded_size - lost);
  std::filesystem::remove_all(dir);
}

// A file cut short (as a crash can leave it) can't be scanned: recovery refuses it, in a dry run
// and with apply, and the file is left exactly as it was, still under its in-progress name
BOOST_AUTO_TEST_CASE(TruncatedFileIsNotRecovered)
{
  const auto dir = make_test_dir("TruncatedFileIsNotRecovered");
  const std::string file_name = dir + "/truncated.hdf5";
  make_unfinished_hdf5_file(file_name, 0);
  const std::string unfinished = file_name + ".writing";
  const auto truncated_size = std::filesystem::file_size(unfinished) / 2;
  std::filesystem::resize_file(unfinished, truncated_size);

  BOOST_CHECK_THROW(daqdatafilelibs::recover_raw_data_file(unfinished, false), daqdatafilelibs::RecoveryFailed);
  BOOST_CHECK_THROW(daqdatafilelibs::recover_raw_data_file(unfinished, true), daqdatafilelibs::RecoveryFailed);
  BOOST_REQUIRE(std::filesystem::exists(unfinished));
  BOOST_REQUIRE_EQUAL(std::filesystem::file_size(unfinished), truncated_size);
  BOOST_REQUIRE(!std::filesystem::exists(file_name));
  std::filesystem::remove_all(dir);
}

// Files whose timestamps are strings (layout versions <= 5) are read too
BOOST_AUTO_TEST_CASE(StringTimestamps)
{
  const auto dir = make_test_dir("StringTimestamps");
  const std::string file_name = dir + "/strings.hdf5";
  {
    auto writer = daqdatafilelibs::create_raw_data_file(file_name, make_metadata(), make_geo_id_map());
    writer->close();
  }
  {
    HighFive::File file(file_name, HighFive::File::ReadWrite);
    file.deleteAttribute("creation_timestamp");
    file.createAttribute("creation_timestamp", std::string("1600000000456"));
  }
  auto reader = daqdatafilelibs::open_raw_data_file(file_name);
  BOOST_REQUIRE_EQUAL(reader->get_metadata().creation_timestamp_ms, 1600000000456);
  reader->close();
  std::filesystem::remove_all(dir);
}

namespace {
// Rewrites a file written at the current layout version into the layout of version 7, the last one
// before fragment headers became attributes: each fragment's dataset holds the whole fragment
void
convert_to_layout_version_7(const std::string& file_name)
{
  HDF5ReaderBackend reader(true);
  reader.open(file_name);
  auto& file = reader.get_file();
  for (auto const& record_id : reader.read_record_ids()) {
    for (auto const& source_id : reader.read_record_index(record_id).get_fragment_source_ids()) {
      const std::string path = reader.get_dataset_path(record_id, source_id);
      auto fragment = reader.read_fragment(path);
      const auto slash = path.rfind('/');
      auto group = file.getGroup(path.substr(0, slash));
      group.unlink(path.substr(slash + 1));
      group.createDataSet<char>(path.substr(slash + 1), HighFive::DataSpace({ fragment.size, 1 }))
        .write_raw(fragment.data.get());
    }
  }
  file.deleteAttribute("filelayout_version");
  file.createAttribute("filelayout_version", static_cast<uint32_t>(7)); // NOLINT(build/unsigned)
  reader.close();
}

// Replaces the fragment header attribute of a dataset with the given bytes
void
replace_fragment_header_attribute(const std::string& file_name, const std::string& path, const std::vector<char>& bytes)
{
  HighFive::File file(file_name, HighFive::File::ReadWrite);
  auto data_set = file.getDataSet(path);
  data_set.deleteAttribute(HDF5FileLayout::s_fragment_header_attribute_name);
  if (!bytes.empty()) {
    data_set
      .createAttribute<char>(HDF5FileLayout::s_fragment_header_attribute_name, HighFive::DataSpace({ bytes.size() }))
      .write_raw(bytes.data());
  }
}
} // namespace ""

// Files of layout versions 4 to 7 keep the FragmentHeader inside the fragment's dataset: the backend,
// the facade and recovery read and count them as before
BOOST_AUTO_TEST_CASE(ReadsLayoutVersion7)
{
  const auto dir = make_test_dir("ReadsLayoutVersion7");
  const std::string file_name = dir + "/v7.hdf5";
  daqdatafilelibs::FileStats written_stats;
  {
    auto writer = daqdatafilelibs::create_raw_data_file(file_name, make_metadata(), make_geo_id_map());
    writer->write(make_trigger_record(1));
    writer->write(make_trigger_record(2));
    writer->close();
    written_stats = writer->get_metadata().stats;
  }
  convert_to_layout_version_7(file_name);
  constexpr size_t fragment_size = sizeof(daqdataformats::FragmentHeader) + fragment_payload_size;
  const auto original = make_trigger_record(2);

  {
    auto reader = daqdatafilelibs::open_raw_data_file(file_name);
    BOOST_REQUIRE_EQUAL(reader->get_metadata().layout_version, 7);
    auto record = reader->get_trigger_record(RecordID{ 2 });
    BOOST_REQUIRE_EQUAL(record.get_fragments_ref().size(), test_fragments.size());
    for (auto const& expected : original.get_fragments_ref()) {
      auto fragment = reader->get_fragment(RecordID{ 2 }, expected->get_element_id());
      BOOST_REQUIRE_EQUAL(fragment->get_size(), expected->get_size());
      BOOST_REQUIRE_EQUAL(
        std::memcmp(fragment->get_storage_location(), expected->get_storage_location(), expected->get_size()), 0);
    }

    auto& backend = dynamic_cast<HDF5ReaderBackend&>(reader->get_backend()); // NOLINT(runtime/rtti)
    const std::string path = backend.get_dataset_path(RecordID{ 2 }, test_fragments[0].source_id);
    BOOST_REQUIRE_EQUAL(backend.read_dataset(path).size, fragment_size);
    BOOST_REQUIRE_EQUAL(backend.read_fragment(path).size, fragment_size);
    BOOST_REQUIRE_EQUAL(backend.read_fragment_header(path).size, fragment_size);
    reader->close();
  }
  {
    HDF5RawDataFile file(file_name);
    const auto rid = std::make_pair<uint64_t, daqdataformats::sequence_number_t>(2, 0); // NOLINT(build/unsigned)
    auto fragment = file.get_frag_ptr(rid, test_fragments[2].source_id);
    BOOST_REQUIRE_EQUAL(fragment->get_size(), fragment_size);
    BOOST_REQUIRE_EQUAL(fragment->get_element_id(), test_fragments[2].source_id);
    auto header = file.get_frag_header(rid, test_fragments[2].source_id);
    BOOST_REQUIRE_EQUAL(std::memcmp(&header, fragment->get_storage_location(), sizeof(header)), 0);
    file.close();
  }

  // the same bytes are stored as at version 8, so recovery counts the same totals
  auto scan = HDF5WriterBackend().scan_for_recovery(file_name);
  BOOST_REQUIRE_EQUAL(scan.readable_records, 2);
  BOOST_REQUIRE_EQUAL(scan.calculated_stats.uncompressed_raw_data_size, written_stats.uncompressed_raw_data_size);
  BOOST_REQUIRE_EQUAL(scan.calculated_stats.recorded_size, written_stats.recorded_size);
  std::filesystem::remove_all(dir);
}

// A fragment header attribute that is missing, the wrong size, or disagrees with the stored payload
// is reported, not turned into a fragment
BOOST_AUTO_TEST_CASE(BadFragmentHeaderAttribute)
{
  const auto dir = make_test_dir("BadFragmentHeaderAttribute");
  const std::string file_name = dir + "/bad.hdf5";
  {
    auto writer = daqdatafilelibs::create_raw_data_file(file_name, make_metadata(), make_geo_id_map());
    writer->write(make_trigger_record(1));
    writer->close();
  }
  std::string path;
  daqdataformats::FragmentHeader header;
  {
    HDF5ReaderBackend reader;
    reader.open(file_name);
    path = reader.get_dataset_path(RecordID{ 1 }, test_fragments[0].source_id);
    header = reader.read_fragment_header(path);
    reader.close();
  }
  auto read_fragment = [&]() {
    HDF5ReaderBackend reader;
    reader.open(file_name);
    auto fragment = reader.read_fragment(path);
    reader.close();
    return fragment;
  };

  auto wrong_size = header;
  wrong_size.size += 1;
  std::vector<char> bytes(sizeof(header));
  std::memcpy(bytes.data(), &wrong_size, sizeof(header));
  replace_fragment_header_attribute(file_name, path, bytes);
  BOOST_REQUIRE_THROW(read_fragment(), FragmentSizeMismatch);

  replace_fragment_header_attribute(file_name, path, std::vector<char>(sizeof(header) - 1));
  BOOST_REQUIRE_THROW(read_fragment(), InvalidHDF5Attribute);

  replace_fragment_header_attribute(file_name, path, {});
  BOOST_REQUIRE_THROW(read_fragment(), InvalidHDF5Attribute);
  std::filesystem::remove_all(dir);
}

// The facade's get_frag_header() reports a record that isn't in the file as get_frag_ptr() does
BOOST_AUTO_TEST_CASE(FacadeFragHeaderForMissingRecord)
{
  const auto dir = make_test_dir("FacadeFragHeaderForMissingRecord");
  const std::string file_name = dir + "/missing.hdf5";
  {
    auto writer = daqdatafilelibs::create_raw_data_file(file_name, make_metadata(), make_geo_id_map());
    writer->write(make_trigger_record(1));
    writer->close();
  }
  HDF5RawDataFile file(file_name);
  const auto rid = std::make_pair<uint64_t, daqdataformats::sequence_number_t>(5, 0); // NOLINT(build/unsigned)
  BOOST_REQUIRE_THROW(file.get_frag_ptr(rid, test_fragments[0].source_id), RecordIDNotFound);
  BOOST_REQUIRE_THROW(file.get_frag_header(rid, test_fragments[0].source_id), RecordIDNotFound);
  file.close();
  std::filesystem::remove_all(dir);
}

// R1: a file of a layout version newer than this release writes is refused, not read with the current rules
BOOST_AUTO_TEST_CASE(RefusesNewerLayoutVersion)
{
  const auto dir = make_test_dir("RefusesNewerLayoutVersion");
  const std::string file_name = dir + "/newer.hdf5";
  {
    auto writer = daqdatafilelibs::create_raw_data_file(file_name, make_metadata(), make_geo_id_map());
    writer->write(make_trigger_record(1));
    writer->close();
  }
  {
    HighFive::File file(file_name, HighFive::File::ReadWrite);
    file.deleteAttribute("filelayout_version");
    file.createAttribute("filelayout_version", HDF5FileLayout::s_file_layout_version + 1);
  }
  HDF5ReaderBackend reader;
  BOOST_REQUIRE_THROW(reader.open(file_name), IncompatibleFileLayoutVersion);
  BOOST_REQUIRE_THROW(daqdatafilelibs::open_raw_data_file(file_name), daqdatafilelibs::FileOpenFailed);
  BOOST_REQUIRE_THROW(HDF5RawDataFile{ file_name }, IncompatibleFileLayoutVersion);
  std::filesystem::remove_all(dir);
}

// R2: the facade's get_frag_header() refuses the record header's SourceID, which is not a fragment
BOOST_AUTO_TEST_CASE(FacadeFragHeaderRefusesRecordHeader)
{
  const auto dir = make_test_dir("FacadeFragHeaderRefusesRecordHeader");
  const std::string file_name = dir + "/header.hdf5";
  {
    auto writer = daqdatafilelibs::create_raw_data_file(file_name, make_metadata(), make_geo_id_map());
    writer->write(make_trigger_record(1));
    writer->close();
  }
  HDF5RawDataFile file(file_name);
  const auto rid = std::make_pair<uint64_t, daqdataformats::sequence_number_t>(1, 0); // NOLINT(build/unsigned)
  BOOST_REQUIRE_THROW(file.get_frag_header(rid, header_source_id), SourceIDNotFound);
  file.close();
  std::filesystem::remove_all(dir);
}

// R3: the facade's get_valid_dataset() works on a file being written, as get_dataset_paths() does
BOOST_AUTO_TEST_CASE(FacadeGetValidDatasetWhileWriting)
{
  const auto dir = make_test_dir("FacadeGetValidDatasetWhileWriting");
  HDF5RawDataFile facade(dir + "/writing.hdf5",
                         42,
                         3,
                         "HDF5Backend_test",
                         default_file_layout_parameters(RecordType::kTriggerRecord),
                         daqdatafilelibs::geo_id_map_to_encoded(make_geo_id_map()));
  facade.write(make_trigger_record(1));
  auto paths = facade.get_dataset_paths();
  BOOST_REQUIRE_EQUAL(paths.size(), 1 + test_fragments.size());
  for (auto const& path : paths) {
    BOOST_REQUIRE(facade.get_valid_dataset(path).isValid());
  }
  facade.close();
  std::filesystem::remove_all(dir);
}

namespace {
// true if the exception is the named hdf5libs Issue
bool
is_issue(const ers::Issue& issue, const std::string& class_name)
{
  return std::string(issue.get_class_name()) == "hdf5libs::" + class_name;
}
} // namespace ""

// R4: data shorter than a FragmentHeader is reported as such, by the writer and by the pre-v8 reader
BOOST_AUTO_TEST_CASE(ShortFragmentIsReportedAsTooShort)
{
  const auto dir = make_test_dir("ShortFragmentIsReportedAsTooShort");
  const std::string file_name = dir + "/short.hdf5";
  {
    HDF5WriterBackend backend;
    backend.open(file_name, make_metadata(), make_geo_id_map());
    auto record = make_trigger_record(1);
    auto const& header = record.get_header_ref();
    daqdatafilelibs::RecordIndex index(RecordID{ 1 }, header_source_id);
    index.add_fragment(test_fragments[0].source_id,
                       daqdatafilelibs::FragmentInfo{ test_fragments[0].fragment_type, test_fragments[0].subdetector });
    const std::vector<char> too_short(10, 'x');
    BOOST_REQUIRE_EXCEPTION(
      backend.write_record(
        index,
        daqdatafilelibs::BlobView{ header_source_id, header.get_storage_location(), header.get_total_size_bytes() },
        { daqdatafilelibs::BlobView{ test_fragments[0].source_id, too_short.data(), too_short.size() } }),
      ers::Issue,
      [](const ers::Issue& issue) { return is_issue(issue, "FragmentTooShort"); });
    backend.discard_record(RecordID{ 1 });
    backend.close(make_metadata());
  }

  const std::string v7_name = dir + "/v7.hdf5";
  {
    auto writer = daqdatafilelibs::create_raw_data_file(v7_name, make_metadata(), make_geo_id_map());
    writer->write(make_trigger_record(1));
    writer->close();
  }
  convert_to_layout_version_7(v7_name);
  std::string path;
  {
    HDF5ReaderBackend reader(true);
    reader.open(v7_name);
    path = reader.get_dataset_path(RecordID{ 1 }, test_fragments[0].source_id);
    const auto slash = path.rfind('/');
    auto group = reader.get_file().getGroup(path.substr(0, slash));
    group.unlink(path.substr(slash + 1));
    const std::vector<char> too_short(10, 'x');
    group.createDataSet<char>(path.substr(slash + 1), HighFive::DataSpace({ too_short.size(), 1 }))
      .write_raw(too_short.data());
    reader.close();
  }
  HDF5ReaderBackend reader;
  reader.open(v7_name);
  BOOST_REQUIRE_EXCEPTION(reader.read_fragment_header(path), ers::Issue, [](const ers::Issue& issue) {
    return is_issue(issue, "FragmentTooShort");
  });
  reader.close();
  std::filesystem::remove_all(dir);
}

BOOST_AUTO_TEST_SUITE_END()
