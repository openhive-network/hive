#pragma once
#include <hive/chain/hive_fwd.hpp>
#include <hive/plugins/chain/chain_plugin.hpp>

#include <graphene/net/core_messages.hpp>
#include <graphene/net/node_configuration.hpp>
#include <graphene/net/peer_database.hpp>

#include <appbase/application.hpp>
#include <fc/network/ip.hpp>

#define HIVE_P2P_PLUGIN_NAME "p2p"

namespace hive { namespace plugins { namespace p2p {
namespace bpo = boost::program_options;

struct api_peer_status // mirrors graphene::net::peer_status
{
  api_peer_status(uint32_t           version,
                  fc::ip::endpoint   host,
                  fc::variant_object info) :
     version(version), host(host), info(info)
  {}
  api_peer_status(){}

  uint32_t           version;
  fc::ip::endpoint   host;
  fc::variant_object info;
};

namespace detail { class p2p_plugin_impl; }

class p2p_plugin : public appbase::plugin<p2p_plugin>
{
public:
  APPBASE_PLUGIN_REQUIRES((plugins::chain::chain_plugin))

  p2p_plugin();
  virtual ~p2p_plugin();

  virtual void set_program_options(bpo::options_description &,
                                   bpo::options_description &config_file_options) override;

  static const std::string& name() { static std::string name = HIVE_P2P_PLUGIN_NAME; return name; }

  virtual void plugin_initialize(const bpo::variables_map& options) override;
  virtual void plugin_startup() override;
  virtual void plugin_pre_shutdown() override;
  virtual void plugin_shutdown() override;
  virtual void plugin_finalize_startup() override;

  void broadcast_block(const std::shared_ptr<hive::chain::full_block_type>& full_block);
  void broadcast_transaction(const std::shared_ptr<hive::chain::full_transaction_type>& full_transaction);
  /// As broadcast_block() and broadcast_transaction(), but without waiting for the p2p thread, for the chain's writer
  /// thread: the items are broadcast in the order they were handed over this way, and dropped once p2p is shutting down
  void broadcast_block_without_waiting(const std::shared_ptr<hive::chain::full_block_type>& full_block);
  void broadcast_transaction_without_waiting(const std::shared_ptr<hive::chain::full_transaction_type>& full_transaction);
  void set_block_production( bool producing_blocks );
  fc::variant_object get_info();
  /// the parameters the p2p node runs with, after p2p-parameters and the p2p options are applied
  graphene::net::node_configuration get_advanced_node_parameters();
  void add_node(const fc::ip::endpoint& endpoint);
  void set_allowed_peers(const std::vector<graphene::net::node_id_t>& allowed_peers);
  std::vector< api_peer_status > get_connected_peers();
  /// the endpoints the node knows of to dial, with its connection attempts to each and the last error
  std::vector< graphene::net::potential_peer_record > get_potential_peers();


private:
  std::unique_ptr< detail::p2p_plugin_impl > my;
};

} } } // hive::plugins::p2p
FC_REFLECT( hive::plugins::p2p::api_peer_status,
   (version)(host)(info) )
