/**
 * @file HDF5WriteReadTriggerRecord_test.cxx Application that tests and demonstrates
 * the write/read functions of the HDF5RawDataFile class.
 *
 * This is part of the DUNE DAQ Application Framework, copyright 2020.
 * Licensing/copyright details are in the COPYING file that you should have
 * received with this code.
 */

#include "hdf5libs/HDF5RawDataFile.hpp"
#include "hdf5libs/test/HDF5TestUtils.hpp"

#include "detdataformats/DetID.hpp"

#define BOOST_TEST_MODULE HDF5WriteReadTriggerRecord_test // NOLINT

#include "boost/test/unit_test.hpp"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <regex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

using namespace dunedaq::hdf5libs;

constexpr int run_number = 53;
constexpr int file_index = 0;
const std::string application_name = "HDF5WriteReadTriggerRecord_test";
constexpr size_t fragment_size = 100;
constexpr size_t element_count_tpc = 4;
constexpr size_t element_count_pds = 4;
constexpr size_t element_count_ta = 4;
constexpr size_t element_count_tc = 1;
size_t compressed_raw_data_size;
size_t uncompressed_raw_data_size;

const size_t components_per_record = element_count_tpc + element_count_pds + element_count_ta + element_count_tc;

HDF5FileLayoutParameters
create_file_layout_params()
{
  dunedaq::hdf5libs::HDF5PathParameters params_tpc;
  params_tpc.detector_group_type = "Detector_Readout";
  params_tpc.detector_group_name = "TPC";
  params_tpc.element_name_prefix = "Link";
  params_tpc.digits_for_element_number = 5;

  // dunedaq::hdf5libs::hdf5filelayout::PathParams params_pds;
  // params_pds.detector_group_type = "PDS";
  // params_pds.detector_group_name = "PDS";
  // params_pds.element_name_prefix = "Element";
  // params_pds.digits_for_element_number = 5;

  // note, for unit test json equality checks, 'PDS' needs to come before
  //'TPC', as on reading back the filelayout it looks like it's alphabetical.
  std::vector<dunedaq::hdf5libs::HDF5PathParameters> param_list;
  // param_list.push_back(params_pds);
  param_list.push_back(params_tpc);

  dunedaq::hdf5libs::HDF5FileLayoutParameters layout_params;
  layout_params.path_params_list = param_list;
  layout_params.record_name_prefix = "TriggerRecord";
  layout_params.digits_for_record_number = 6;
  layout_params.digits_for_sequence_number = 4;
  layout_params.record_header_dataset_name = "TriggerRecordHeader";

  return layout_params;
}

std::vector<dunedaq::daqdataformats::ComponentRequest>
create_component_requests(dunedaq::daqdataformats::timestamp_t ts)
{
  std::vector<dunedaq::daqdataformats::ComponentRequest> components;
  // loop over elements tpc
  for (size_t ele_num = 0; ele_num < element_count_tpc; ++ele_num) {

    auto sid =
      dunedaq::daqdataformats::SourceID(dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout, ele_num);

    components.emplace_back(sid, ts, ts);

  } // end loop over elements

  // loop over elements pds
  for (size_t ele_num = 0; ele_num < element_count_pds; ++ele_num) {
    auto sid = dunedaq::daqdataformats::SourceID(dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout,
                                                 ele_num + element_count_tpc);

    components.emplace_back(sid, ts, ts);

  } // end loop over elements

  // loop over TriggerActivity
  for (size_t ele_num = 0; ele_num < element_count_ta; ++ele_num) {

    auto sid = dunedaq::daqdataformats::SourceID(dunedaq::daqdataformats::SourceID::Subsystem::kTrigger, ele_num);

    components.emplace_back(sid, ts, ts);

  } // end loop over elements

  // loop over TriggerCandidate
  for (size_t ele_num = 0; ele_num < element_count_tc; ++ele_num) {

    auto sid = dunedaq::daqdataformats::SourceID(dunedaq::daqdataformats::SourceID::Subsystem::kTrigger,
                                                 ele_num + element_count_ta);

    components.emplace_back(sid, ts, ts);

  } // end loop over elements
  return components;
}

dunedaq::daqdataformats::TriggerRecord
create_trigger_record(uint64_t trig_num)
{
  // setup our dummy_data
  std::vector<char> dummy_vector(fragment_size);
  char* dummy_data = dummy_vector.data();

  // get a timestamp for this trigger
  int64_t ts = std::chrono::duration_cast<std::chrono::milliseconds>(system_clock::now().time_since_epoch()).count();

  // create TriggerRecordHeader
  dunedaq::daqdataformats::TriggerRecordHeader trh(create_component_requests(ts));
  trh.set_trigger_number(trig_num);
  trh.set_trigger_timestamp(ts);
  trh.set_run_number(run_number);
  trh.set_sequence_number(0);
  trh.set_max_sequence_number(1);
  trh.set_element_id(dunedaq::daqdataformats::SourceID(dunedaq::daqdataformats::SourceID::Subsystem::kTRBuilder, 0));

  // create our TriggerRecord
  dunedaq::daqdataformats::TriggerRecord tr(trh);

  // loop over elements tpc
  for (size_t ele_num = 0; ele_num < element_count_tpc; ++ele_num) {

    // create our fragment
    dunedaq::daqdataformats::FragmentHeader fh;
    fh.trigger_number = trig_num;
    fh.trigger_timestamp = ts;
    fh.window_begin = ts;
    fh.window_end = ts;
    fh.run_number = run_number;
    fh.fragment_type =
      static_cast<dunedaq::daqdataformats::fragment_type_t>(dunedaq::daqdataformats::FragmentType::kWIB);
    fh.sequence_number = 0;
    fh.detector_id = static_cast<uint16_t>(dunedaq::detdataformats::DetID::Subdetector::kHD_TPC);
    fh.element_id =
      dunedaq::daqdataformats::SourceID(dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout, ele_num);

    std::unique_ptr<dunedaq::daqdataformats::Fragment> frag_ptr(
      new dunedaq::daqdataformats::Fragment(dummy_data, fragment_size));
    frag_ptr->set_header_fields(fh);

    // add fragment to TriggerRecord
    tr.add_fragment(std::move(frag_ptr));

  } // end loop over elements

  // loop over elements pds
  for (size_t ele_num = 0; ele_num < element_count_pds; ++ele_num) {

    // create our fragment
    dunedaq::daqdataformats::FragmentHeader fh;
    fh.trigger_number = trig_num;
    fh.trigger_timestamp = ts;
    fh.window_begin = ts;
    fh.window_end = ts;
    fh.run_number = run_number;
    fh.fragment_type =
      static_cast<dunedaq::daqdataformats::fragment_type_t>(dunedaq::daqdataformats::FragmentType::kDAPHNE);
    fh.sequence_number = 0;
    fh.detector_id = static_cast<uint16_t>(dunedaq::detdataformats::DetID::Subdetector::kHD_PDS);
    fh.element_id = dunedaq::daqdataformats::SourceID(dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout,
                                                      ele_num + element_count_tpc);

    std::unique_ptr<dunedaq::daqdataformats::Fragment> frag_ptr(
      new dunedaq::daqdataformats::Fragment(dummy_data, fragment_size));
    frag_ptr->set_header_fields(fh);

    // add fragment to TriggerRecord
    tr.add_fragment(std::move(frag_ptr));

  } // end loop over elements

  // loop over TriggerActivity
  for (size_t ele_num = 0; ele_num < element_count_ta; ++ele_num) {

    // create our fragment
    dunedaq::daqdataformats::FragmentHeader fh;
    fh.trigger_number = trig_num;
    fh.trigger_timestamp = ts;
    fh.window_begin = ts;
    fh.window_end = ts;
    fh.run_number = run_number;
    fh.fragment_type =
      static_cast<dunedaq::daqdataformats::fragment_type_t>(dunedaq::daqdataformats::FragmentType::kTriggerActivity);
    fh.sequence_number = 0;
    fh.detector_id = static_cast<uint16_t>(dunedaq::detdataformats::DetID::Subdetector::kDAQ);
    fh.element_id = dunedaq::daqdataformats::SourceID(dunedaq::daqdataformats::SourceID::Subsystem::kTrigger, ele_num);

    std::unique_ptr<dunedaq::daqdataformats::Fragment> frag_ptr(
      new dunedaq::daqdataformats::Fragment(dummy_data, fragment_size));
    frag_ptr->set_header_fields(fh);

    // add fragment to TriggerRecord
    tr.add_fragment(std::move(frag_ptr));

  } // end loop over elements

  // loop over TriggerCandidate
  for (size_t ele_num = 0; ele_num < element_count_tc; ++ele_num) {

    // create our fragment
    dunedaq::daqdataformats::FragmentHeader fh;
    fh.trigger_number = trig_num;
    fh.trigger_timestamp = ts;
    fh.window_begin = ts;
    fh.window_end = ts;
    fh.run_number = run_number;
    fh.fragment_type =
      static_cast<dunedaq::daqdataformats::fragment_type_t>(dunedaq::daqdataformats::FragmentType::kTriggerCandidate);
    fh.sequence_number = 0;
    fh.detector_id = static_cast<uint16_t>(dunedaq::detdataformats::DetID::Subdetector::kDAQ);
    fh.element_id = dunedaq::daqdataformats::SourceID(dunedaq::daqdataformats::SourceID::Subsystem::kTrigger,
                                                      ele_num + element_count_ta);

    std::unique_ptr<dunedaq::daqdataformats::Fragment> frag_ptr(
      new dunedaq::daqdataformats::Fragment(dummy_data, fragment_size));
    frag_ptr->set_header_fields(fh);

    // add fragment to TriggerRecord
    tr.add_fragment(std::move(frag_ptr));

  } // end loop over elements

  return tr;
}

struct FileWriteFixture
{
  FileWriteFixture(int num_triggers = 5, unsigned comp_lvl = 0, uint64_t trigger_record_number_offset = 0)
    : trigger_count(num_triggers)
    , compression_level(comp_lvl)
    , file_path(std::filesystem::temp_directory_path())
    , hdf5_filename("demo" + std::to_string(getpid()) + "_" + std::string(getenv("USER") ? getenv("USER") : "") +
                    "_comp" + std::to_string(compression_level) + ".hdf5")
    , fl_pars(create_file_layout_params())
    , recorded_size_at_write(0)
  {
    delete_files_matching_pattern(file_path, hdf5_filename);

    // create src-geo id map
    auto srcid_geoid_map = create_srcid_geoid_map();
    // create the file
    std::unique_ptr<HDF5RawDataFile> h5file_ptr(new HDF5RawDataFile(file_path + "/" + hdf5_filename,
                                                                    run_number,
                                                                    file_index,
                                                                    application_name,
                                                                    fl_pars,
                                                                    srcid_geoid_map,
                                                                    compression_level));

    // write several events, each with several fragments
    for (uint64_t idx = 0; idx < trigger_count; ++idx) {
      // Allow for the possibility of large trigger record numbers, otherwise just write trigger_count fragments
      trigger_number = (trigger_record_number_offset == 0)
                         ? idx + 1                                   // Sequential numbering
                         : 1 + (idx * trigger_record_number_offset); // Large offset numbering

      h5file_ptr->write(create_trigger_record(trigger_number));
    }

    // get recorded size for checking
    recorded_size_at_write = h5file_ptr->get_recorded_size();

    h5file_ptr.reset(); // explicit destruction
  }
  ~FileWriteFixture() { delete_files_matching_pattern(file_path, hdf5_filename); }

  void read_file_attributes()
  {
    // open file for reading now
    h5file_ptr.reset(new HDF5RawDataFile(file_path + "/" + hdf5_filename));

    // check attributes
    auto recorded_size_attr = h5file_ptr->get_attribute<size_t>("recorded_size");
    auto run_number_attr = h5file_ptr->get_attribute<size_t>("run_number");
    auto file_index_attr = h5file_ptr->get_attribute<size_t>("file_index");
    auto app_name_attr = h5file_ptr->get_attribute<std::string>("application_name");
    auto record_type_attr = h5file_ptr->get_attribute<std::string>("record_type");
    auto compression_level_attr = h5file_ptr->get_attribute<unsigned>("compression_level");
    BOOST_REQUIRE_EQUAL(recorded_size_at_write, recorded_size_attr);
    BOOST_REQUIRE_EQUAL(run_number, run_number_attr);
    BOOST_REQUIRE_EQUAL(file_index, file_index_attr);
    BOOST_REQUIRE_EQUAL(application_name, app_name_attr);
    BOOST_REQUIRE_EQUAL("TriggerRecord", record_type_attr);
    BOOST_REQUIRE_EQUAL(this->compression_level, compression_level_attr);

    // extract and check file layout parameters
    auto file_layout_parameters_read = h5file_ptr->get_file_layout().get_file_layout_params();
    BOOST_REQUIRE_EQUAL(fl_pars.to_json(), file_layout_parameters_read.to_json());

    if (this->compression_level == 0) {
      uncompressed_raw_data_size = recorded_size_at_write;
    } else {
      compressed_raw_data_size = recorded_size_at_write;
      BOOST_ASSERT(compressed_raw_data_size < uncompressed_raw_data_size);
    }
  }

  void read_file_datasets()
  {
    // open file for reading now
    h5file_ptr.reset(new HDF5RawDataFile(file_path + "/" + hdf5_filename));

    auto trigger_record_ids = h5file_ptr->get_all_trigger_record_ids();
    BOOST_REQUIRE_EQUAL(trigger_count, trigger_record_ids.size());

    auto first_trigger_record_id = *(trigger_record_ids.begin());
    auto last_trigger_record_id = *(std::next(trigger_record_ids.begin(), trigger_record_ids.size() - 1));
    BOOST_REQUIRE_EQUAL(1, first_trigger_record_id.first);
    BOOST_REQUIRE_EQUAL(trigger_count, last_trigger_record_id.first);

    auto all_datasets = h5file_ptr->get_dataset_paths();
    BOOST_REQUIRE_EQUAL(trigger_count * (1 + components_per_record), all_datasets.size());

    auto all_trh_paths = h5file_ptr->get_trigger_record_header_dataset_paths();
    BOOST_REQUIRE_EQUAL(trigger_count, all_trh_paths.size());

    auto all_frag_paths = h5file_ptr->get_all_fragment_dataset_paths();
    BOOST_REQUIRE_EQUAL(trigger_count * components_per_record, all_frag_paths.size());

    for (const std::string& frag_path : all_frag_paths) {
      HighFive::DataSet frag_dset = h5file_ptr->get_valid_dataset(frag_path);
      auto header_bytes =
        h5file_ptr->get_attribute<std::vector<char>>(frag_dset, HDF5RawDataFile::s_fragment_header_attr_name);
      BOOST_REQUIRE_EQUAL(header_bytes.size(), sizeof(dunedaq::daqdataformats::FragmentHeader));
      BOOST_REQUIRE_EQUAL(frag_dset.getSpace().getElementCount(), fragment_size);
    }

    // test access by name
    std::unique_ptr<dunedaq::daqdataformats::TriggerRecordHeader> trh_ptr;
    trh_ptr = h5file_ptr->get_trh_ptr(all_trh_paths.at(2));
    BOOST_REQUIRE_EQUAL(trh_ptr->get_trigger_number(), 3);
    BOOST_REQUIRE_EQUAL(trh_ptr->get_run_number(), run_number);

    // test access by trigger number
    trh_ptr = h5file_ptr->get_trh_ptr(2, 0);
    BOOST_REQUIRE_EQUAL(trh_ptr->get_trigger_number(), 2);
    BOOST_REQUIRE_EQUAL(trh_ptr->get_run_number(), run_number);

    std::unique_ptr<dunedaq::daqdataformats::Fragment> frag_ptr;

    // test access by name
    frag_ptr = h5file_ptr->get_frag_ptr(all_frag_paths.back());
    BOOST_REQUIRE_EQUAL(frag_ptr->get_trigger_number(), last_trigger_record_id.first);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_run_number(), run_number);

    // test access by trigger number, type,  element
    frag_ptr = h5file_ptr->get_frag_ptr(2, 0, "Detector_Readout", 0);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_trigger_number(), 2);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_run_number(), run_number);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_element_id().subsystem,
                        dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_element_id().id, 0);

    // test access by trigger number, type, element
    frag_ptr = h5file_ptr->get_frag_ptr(4, 0, "Detector_Readout", 4);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_trigger_number(), 4);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_run_number(), run_number);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_element_id().subsystem,
                        dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_element_id().id, 4);

    // test access by passing in SourceID
    dunedaq::daqdataformats::SourceID gid = { dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout, 1 };
    frag_ptr = h5file_ptr->get_frag_ptr(5, 0, gid);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_trigger_number(), 5);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_run_number(), run_number);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_element_id().subsystem,
                        dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_element_id().id, 1);
  }

  void read_file_max_sequence()
  {
    // open file for reading now
    h5file_ptr.reset(new HDF5RawDataFile(file_path + "/" + hdf5_filename));

    auto trigger_record_ids = h5file_ptr->get_all_trigger_record_ids();
    BOOST_REQUIRE_EQUAL(trigger_count, trigger_record_ids.size());

    auto first_trigger_record_id = *(trigger_record_ids.begin());
    auto last_trigger_record_id = *(std::next(trigger_record_ids.begin(), trigger_record_ids.size() - 1));
    BOOST_REQUIRE_EQUAL(1, first_trigger_record_id.first);
    BOOST_REQUIRE_EQUAL(trigger_count, last_trigger_record_id.first);

    auto all_datasets = h5file_ptr->get_dataset_paths();
    BOOST_REQUIRE_EQUAL(trigger_count * (1 + components_per_record), all_datasets.size());

    auto all_trh_paths = h5file_ptr->get_trigger_record_header_dataset_paths();
    BOOST_REQUIRE_EQUAL(trigger_count, all_trh_paths.size());

    auto all_frag_paths = h5file_ptr->get_all_fragment_dataset_paths();
    BOOST_REQUIRE_EQUAL(trigger_count * components_per_record, all_frag_paths.size());

    // test access by name
    std::unique_ptr<dunedaq::daqdataformats::TriggerRecordHeader> trh_ptr;
    trh_ptr = h5file_ptr->get_trh_ptr(all_trh_paths.at(2));
    BOOST_REQUIRE_EQUAL(trh_ptr->get_trigger_number(), 3);
    BOOST_REQUIRE_EQUAL(trh_ptr->get_run_number(), run_number);

    // test access by trigger number
    trh_ptr = h5file_ptr->get_trh_ptr(2, 0);
    BOOST_REQUIRE_EQUAL(trh_ptr->get_trigger_number(), 2);
    BOOST_REQUIRE_EQUAL(trh_ptr->get_run_number(), run_number);

    std::unique_ptr<dunedaq::daqdataformats::Fragment> frag_ptr;

    // test access by name
    frag_ptr = h5file_ptr->get_frag_ptr(all_frag_paths.back());
    BOOST_REQUIRE_EQUAL(frag_ptr->get_trigger_number(), last_trigger_record_id.first);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_run_number(), run_number);

    // test access by trigger number, type, element
    frag_ptr = h5file_ptr->get_frag_ptr(2, 0, "Detector_Readout", 0);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_trigger_number(), 2);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_run_number(), run_number);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_element_id().subsystem,
                        dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_element_id().id, 0);

    // test access by trigger number, type, element
    frag_ptr = h5file_ptr->get_frag_ptr(4, 0, "Detector_Readout", 4);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_trigger_number(), 4);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_run_number(), run_number);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_element_id().subsystem,
                        dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_element_id().id, 4);

    // test access by passing in SourceID
    dunedaq::daqdataformats::SourceID gid = { dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout, 1 };
    frag_ptr = h5file_ptr->get_frag_ptr(5, 0, gid);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_trigger_number(), 5);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_run_number(), run_number);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_element_id().subsystem,
                        dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout);
    BOOST_REQUIRE_EQUAL(frag_ptr->get_element_id().id, 1);
  }

  void read_write_large_trigger_numbers()
  {
    // open file for reading now
    h5file_ptr.reset(new HDF5RawDataFile(file_path + "/" + hdf5_filename));

    auto trigger_record_ids = h5file_ptr->get_all_trigger_record_ids();
    BOOST_REQUIRE_EQUAL(trigger_count, trigger_record_ids.size());

    auto first_trigger_record_id = *(trigger_record_ids.begin());
    auto last_trigger_record_id = *(std::next(trigger_record_ids.begin(), trigger_record_ids.size() - 1));
    BOOST_REQUIRE_EQUAL(1, first_trigger_record_id.first);
    BOOST_REQUIRE_EQUAL(trigger_number, last_trigger_record_id.first);
    BOOST_REQUIRE(trigger_number > 0xffffffff);
  }

  void read_unknown_source_id()
  {
    // open file for reading now
    h5file_ptr.reset(new HDF5RawDataFile(file_path + "/" + hdf5_filename));

    dunedaq::daqdataformats::SourceID unknown_sid = { dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout,
                                                      9999 };
    BOOST_REQUIRE_THROW(h5file_ptr->get_frag_ptr(1, 0, unknown_sid), dunedaq::hdf5libs::SourceIDNotFound);
    BOOST_REQUIRE(h5file_ptr->get_geo_ids_for_source_id(std::make_pair(1, 0), unknown_sid).empty());

    // The failed lookups must not have disturbed the record's contents.
    BOOST_REQUIRE_EQUAL(h5file_ptr->get_fragment_source_ids(1, 0).size(), components_per_record);
    dunedaq::daqdataformats::SourceID known_sid = { dunedaq::daqdataformats::SourceID::Subsystem::kDetectorReadout, 1 };
    BOOST_REQUIRE_EQUAL(h5file_ptr->get_frag_ptr(1, 0, known_sid)->get_element_id().id, 1);
  }

  // Reads every record repeatedly through both the dataset-path and the (record, SourceID)
  // overloads, adopting and freeing every buffer; under ASan this checks buffer ownership.
  void read_through_all_overloads(int repeats = 3)
  {
    h5file_ptr.reset(new HDF5RawDataFile(file_path + "/" + hdf5_filename));
    auto record_ids = h5file_ptr->get_all_record_ids();
    BOOST_REQUIRE_EQUAL(record_ids.size(), trigger_count);
    for (int pass = 0; pass < repeats; ++pass) {
      for (auto const& rid : record_ids) {
        auto trh_by_id = h5file_ptr->get_trh_ptr(rid);
        auto trh_by_path = h5file_ptr->get_trh_ptr(h5file_ptr->get_record_header_dataset_path(rid));
        BOOST_REQUIRE_EQUAL(trh_by_path->get_total_size_bytes(), trh_by_id->get_total_size_bytes());
        BOOST_REQUIRE(std::memcmp(trh_by_path->get_storage_location(),
                                  trh_by_id->get_storage_location(),
                                  trh_by_id->get_total_size_bytes()) == 0);

        auto paths = h5file_ptr->get_fragment_dataset_paths(rid);
        BOOST_REQUIRE_EQUAL(paths.size(), components_per_record);
        for (auto const& path : paths) {
          auto frag_by_path = h5file_ptr->get_frag_ptr(path);
          auto frag_by_sid = h5file_ptr->get_frag_ptr(rid, frag_by_path->get_element_id());
          auto const header_by_sid = h5file_ptr->get_frag_header(rid, frag_by_path->get_element_id());
          auto const header_by_path = h5file_ptr->get_frag_header(path);
          BOOST_REQUIRE_EQUAL(header_by_sid.trigger_number, rid.first);
          BOOST_REQUIRE(std::memcmp(&header_by_sid, frag_by_path->get_storage_location(), sizeof(header_by_sid)) == 0);
          BOOST_REQUIRE(std::memcmp(&header_by_path, &header_by_sid, sizeof(header_by_sid)) == 0);
          BOOST_REQUIRE_EQUAL(frag_by_sid->get_size(), frag_by_path->get_size());
          BOOST_REQUIRE(std::memcmp(frag_by_sid->get_storage_location(),
                                    frag_by_path->get_storage_location(),
                                    frag_by_path->get_size()) == 0);
        }
      }
    }
    h5file_ptr->close();
  }

  uint64_t trigger_count;
  uint64_t trigger_number;
  unsigned compression_level;
  std::string file_path;
  std::string hdf5_filename;
  HDF5FileLayoutParameters fl_pars;
  size_t recorded_size_at_write;
  std::unique_ptr<HDF5RawDataFile> h5file_ptr;
};

BOOST_AUTO_TEST_SUITE(HDF5WriteReadTriggerRecord_test)

BOOST_AUTO_TEST_CASE(ReadFileAttributes)
{
  FileWriteFixture fixture(5, 0, 0);
  fixture.read_file_attributes();
}

BOOST_AUTO_TEST_CASE(ReadCompressedFileAttributes)
{
  FileWriteFixture fixture(5, 1, 0);
  fixture.read_file_attributes();
}

BOOST_AUTO_TEST_CASE(ReadFileDatasets)
{
  FileWriteFixture fixture(5, 0, 0);
  fixture.read_file_datasets();
}

BOOST_AUTO_TEST_CASE(ReadCompressedFileDatasets)
{
  FileWriteFixture fixture(5, 1, 0);
  fixture.read_file_datasets();
}

BOOST_AUTO_TEST_CASE(ReadFileMaxSequence)
{
  FileWriteFixture fixture(5, 0, 0);
  fixture.read_file_max_sequence();
}

BOOST_AUTO_TEST_CASE(ReadCompressedFileMaxSequence)
{
  FileWriteFixture fixture(5, 1, 0);
  fixture.read_file_max_sequence();
}

BOOST_AUTO_TEST_CASE(LargeTriggerRecordNumbers)
{
  FileWriteFixture fixture(5, 0, 2000000000);
  fixture.read_write_large_trigger_numbers();
}

BOOST_AUTO_TEST_CASE(CompressedLargeTriggerRecordNumbers)
{
  FileWriteFixture fixture(5, 1, 2000000000);
  fixture.read_write_large_trigger_numbers();
}

BOOST_AUTO_TEST_CASE(UnknownSourceID)
{
  FileWriteFixture fixture(5, 0, 0);
  fixture.read_unknown_source_id();
}

BOOST_AUTO_TEST_CASE(ReadThroughAllOverloads)
{
  FileWriteFixture fixture(5, 0, 0);
  fixture.read_through_all_overloads();
}

BOOST_AUTO_TEST_CASE(CompressedReadThroughAllOverloads)
{
  FileWriteFixture fixture(5, 1, 0);
  fixture.read_through_all_overloads();
}

namespace {
std::string
unique_test_file_name(const std::string& stem)
{
  return std::string(std::filesystem::temp_directory_path()) + "/" + stem + std::to_string(getpid()) + "_" +
         std::string(getenv("USER") ? getenv("USER") : "") + ".hdf5";
}

void
write_text_file(const std::string& name, const std::string& contents)
{
  std::ofstream file(name);
  file << contents;
}

std::string
read_text_file(const std::string& name)
{
  std::ifstream file(name);
  return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}
} // namespace ""

BOOST_AUTO_TEST_CASE(ExplicitClose)
{
  const std::string bare_filename = unique_test_file_name("close_test");
  const std::string inprogress_filename = bare_filename + HDF5RawDataFile::s_inprogress_suffix;
  std::filesystem::remove(bare_filename);
  std::filesystem::remove(inprogress_filename);

  HDF5RawDataFile h5file(
    bare_filename, run_number, file_index, application_name, create_file_layout_params(), create_srcid_geoid_map());
  h5file.write(create_trigger_record(1));
  BOOST_REQUIRE_EQUAL(h5file.get_file_name(), inprogress_filename);
  BOOST_REQUIRE(std::filesystem::exists(inprogress_filename));

  h5file.close();
  BOOST_REQUIRE_EQUAL(h5file.get_file_name(), bare_filename);
  BOOST_REQUIRE(std::filesystem::exists(bare_filename));
  BOOST_REQUIRE(!std::filesystem::exists(inprogress_filename));

  // A second close, and the destructor's close, are no-ops.
  BOOST_REQUIRE_NO_THROW(h5file.close());

  // The closing attributes were written.
  HDF5RawDataFile reader(bare_filename);
  BOOST_REQUIRE(reader.get_attribute<size_t>("closing_timestamp") > 0);
  BOOST_REQUIRE_EQUAL(reader.get_all_trigger_record_ids().size(), 1U);
  reader.close();

  std::filesystem::remove(bare_filename);
}

BOOST_AUTO_TEST_CASE(StaleInProgressFileIsNotReused)
{
  const std::string bare_filename = unique_test_file_name("stale_test");
  const std::string inprogress_filename = bare_filename + HDF5RawDataFile::s_inprogress_suffix;
  std::filesystem::remove(bare_filename);

  // Stand-in for a file left behind by a crashed writer.
  const std::string stale_contents = "left over from a crash";
  {
    std::ofstream stale_file(inprogress_filename);
    stale_file << stale_contents;
  }

  BOOST_REQUIRE_THROW(
    HDF5RawDataFile(
      bare_filename, run_number, file_index, application_name, create_file_layout_params(), create_srcid_geoid_map()),
    dunedaq::hdf5libs::FileOpenFailed);

  // The stale file must be untouched, and no final file created.
  std::ifstream stale_file(inprogress_filename);
  std::string contents_after((std::istreambuf_iterator<char>(stale_file)), std::istreambuf_iterator<char>());
  BOOST_REQUIRE_EQUAL(contents_after, stale_contents);
  BOOST_REQUIRE(!std::filesystem::exists(bare_filename));

  std::filesystem::remove(inprogress_filename);
}

// The rename used by close() never replaces an existing file, even without checking first.
BOOST_AUTO_TEST_CASE(RenameWithoutReplacing)
{
  const std::string from = unique_test_file_name("rename_from");
  const std::string to = unique_test_file_name("rename_to");
  write_text_file(from, "new");
  write_text_file(to, "existing");

  try {
    rename_without_replacing(from, to);
    BOOST_FAIL("rename_without_replacing replaced an existing file");
  } catch (std::system_error const& excpt) {
    BOOST_REQUIRE(excpt.code() == std::errc::file_exists);
  }
  BOOST_REQUIRE_EQUAL(read_text_file(from), "new");
  BOOST_REQUIRE_EQUAL(read_text_file(to), "existing");

  std::filesystem::remove(to);
  BOOST_REQUIRE_NO_THROW(rename_without_replacing(from, to));
  BOOST_REQUIRE(!std::filesystem::exists(from));
  BOOST_REQUIRE_EQUAL(read_text_file(to), "new");
  std::filesystem::remove(to);
}

// A fragment whose header size disagrees with its stored header and payload is rejected on read.
BOOST_AUTO_TEST_CASE(FragmentSizeMismatchIsDetected)
{
  const std::string filename = unique_test_file_name("size_mismatch_test");
  std::filesystem::remove(filename);
  {
    HDF5RawDataFile writer(
      filename, run_number, file_index, application_name, create_file_layout_params(), create_srcid_geoid_map());
    writer.write(create_trigger_record(1));
  }

  std::string frag_path;
  {
    HDF5RawDataFile reader(filename);
    frag_path = reader.get_all_fragment_dataset_paths().at(0);
    BOOST_REQUIRE_NO_THROW(reader.get_frag_ptr(frag_path));
  }
  {
    HighFive::File file(filename, HighFive::File::ReadWrite);
    auto attr = file.getDataSet(frag_path).getAttribute(HDF5RawDataFile::s_fragment_header_attr_name);
    auto bytes = attr.read<std::vector<char>>();
    dunedaq::daqdataformats::FragmentHeader header;
    std::memcpy(&header, bytes.data(), sizeof(header));
    header.size += 1;
    std::memcpy(bytes.data(), &header, sizeof(header));
    attr.write(bytes);
  }

  HDF5RawDataFile reader(filename);
  BOOST_REQUIRE_THROW(reader.get_frag_ptr(frag_path), dunedaq::hdf5libs::FragmentSizeMismatch);
  reader.close();
  std::filesystem::remove(filename);
}

// A file is never started if it could not get its final name without replacing an existing file.
BOOST_AUTO_TEST_CASE(ExistingFinalFileIsNotReplaced)
{
  const std::string bare_filename = unique_test_file_name("final_exists_test");
  const std::string inprogress_filename = bare_filename + HDF5RawDataFile::s_inprogress_suffix;
  std::filesystem::remove(inprogress_filename);
  write_text_file(bare_filename, "a finished file");

  BOOST_REQUIRE_THROW(
    HDF5RawDataFile(
      bare_filename, run_number, file_index, application_name, create_file_layout_params(), create_srcid_geoid_map()),
    dunedaq::hdf5libs::FileOpenFailed);
  BOOST_REQUIRE_EQUAL(read_text_file(bare_filename), "a finished file");
  BOOST_REQUIRE(!std::filesystem::exists(inprogress_filename));

  std::filesystem::remove(bare_filename);
}

// If the final name appears while the file is being written, close() fails once, keeps the
// in-progress name (the file stays complete and readable for recovery) and replaces nothing.
BOOST_AUTO_TEST_CASE(FinalNameAppearsBeforeClose)
{
  const std::string bare_filename = unique_test_file_name("final_appears_test");
  const std::string inprogress_filename = bare_filename + HDF5RawDataFile::s_inprogress_suffix;
  std::filesystem::remove(bare_filename);
  std::filesystem::remove(inprogress_filename);

  HDF5RawDataFile h5file(
    bare_filename, run_number, file_index, application_name, create_file_layout_params(), create_srcid_geoid_map());
  h5file.write(create_trigger_record(1));
  write_text_file(bare_filename, "another writer's file");

  BOOST_REQUIRE_THROW(h5file.close(), dunedaq::hdf5libs::FileCloseFailed);
  BOOST_REQUIRE_EQUAL(read_text_file(bare_filename), "another writer's file");
  BOOST_REQUIRE_EQUAL(h5file.get_file_name(), inprogress_filename);
  BOOST_REQUIRE_NO_THROW(h5file.close()); // not retried

  HDF5RawDataFile reader(inprogress_filename);
  BOOST_REQUIRE(reader.get_attribute<size_t>("closing_timestamp") > 0);
  BOOST_REQUIRE_EQUAL(reader.get_all_trigger_record_ids().size(), 1U);
  reader.close();

  std::filesystem::remove(bare_filename);
  std::filesystem::remove(inprogress_filename);
}

BOOST_AUTO_TEST_SUITE_END()
