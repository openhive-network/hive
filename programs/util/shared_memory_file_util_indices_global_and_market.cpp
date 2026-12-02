#include <hive/chain/hive_fwd.hpp>

#include "shared_memory_file_util_indices.hpp"

#include <hive/chain/detail/state/global_property_object_multiindex.hpp>
#include <hive/chain/detail/state/hardfork_property_object_multiindex.hpp>
#include <hive/chain/detail/state/limit_order_object_multiindex.hpp>
#include <hive/chain/detail/state/convert_request_object_multiindex.hpp>
#include <hive/chain/detail/state/collateralized_convert_request_object_multiindex.hpp>
#include <hive/chain/detail/state/liquidity_reward_balance_object_multiindex.hpp>
#include <hive/chain/detail/state/feed_history_object_multiindex.hpp>

namespace shared_memory_file_util
{
  void add_global_and_market_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save)
  {
    save(add_index_to_db<hive::chain::dynamic_global_property_index>(db, read_types));
    save(add_index_to_db<hive::chain::hardfork_property_index>(db, read_types));
    save(add_index_to_db<hive::chain::limit_order_index>(db, read_types));
    save(add_index_to_db<hive::chain::convert_request_index>(db, read_types));
    save(add_index_to_db<hive::chain::collateralized_convert_request_index>(db, read_types));
    save(add_index_to_db<hive::chain::liquidity_reward_balance_index>(db, read_types));
    save(add_index_to_db<hive::chain::feed_history_index>(db, read_types));
  }

  std::optional<std::string> add_dynamic_global_property_index(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types)
  {
    return add_index_to_db<hive::chain::dynamic_global_property_index>(db, read_types);
  }
}
