use plusmc::client_abi as ca;
use plusmc::server_abi as sa;
use std::mem::{offset_of, size_of};

fn lines() -> Vec<String> {
  let mut out = Vec::new();
  macro_rules! size {
    ($ty:ty) => {
      out.push(format!("sizeof {} {}", stringify!($ty), size_of::<$ty>()));
    };
  }
  macro_rules! offset {
    ($ty:ty, $field:ident) => {
      out.push(format!(
        "offsetof {} {} {}",
        stringify!($ty),
        stringify!($field),
        offset_of!($ty, $field)
      ));
    };
  }

  size!(sa::pmc_command_suggestion_request);
  size!(sa::pmc_command_suggestion_list);
  size!(sa::pmc_event);
  size!(sa::pmc_command);
  size!(sa::pmc_command_node);
  size!(sa::pmc_command_tree);
  size!(sa::pmc_player);
  size!(sa::pmc_entity);
  size!(sa::pmc_item);
  size!(sa::pmc_item_enchantment);
  size!(sa::pmc_item_stack);
  size!(sa::pmc_host_api);
  size!(sa::pmc_plugin);
  offset!(sa::pmc_event, block_x);
  offset!(sa::pmc_event, block);
  offset!(sa::pmc_event, block_id);
  offset!(sa::pmc_event, item);
  offset!(sa::pmc_event, entity_id);
  offset!(sa::pmc_event, entity_type);
  offset!(sa::pmc_event, entity_x);
  offset!(sa::pmc_event, killer_name);
  offset!(sa::pmc_event, damage_type);
  offset!(sa::pmc_event, damage_amount);
  offset!(sa::pmc_event, damage_direct_entity_id);
  offset!(sa::pmc_player, name);
  offset!(sa::pmc_player, x);
  offset!(sa::pmc_player, gamemode);
  offset!(sa::pmc_player, entity_id);
  offset!(sa::pmc_player, vx);
  offset!(sa::pmc_entity, type_id);
  out.push(format!(
    "offsetof pmc_entity type {}",
    offset_of!(sa::pmc_entity, r#type)
  ));
  offset!(sa::pmc_entity, name);
  offset!(sa::pmc_entity, x);
  offset!(sa::pmc_entity, health);
  offset!(sa::pmc_entity, age);
  offset!(sa::pmc_entity, vx);
  offset!(sa::pmc_entity, yaw);
  offset!(sa::pmc_entity, pitch);
  offset!(sa::pmc_host_api, log);
  offset!(sa::pmc_host_api, on);
  offset!(sa::pmc_host_api, server_version);
  offset!(sa::pmc_host_api, player_get);
  offset!(sa::pmc_host_api, entities);
  offset!(sa::pmc_host_api, data_dir);
  offset!(sa::pmc_host_api, schedule_async);
  offset!(sa::pmc_host_api, command_level);
  offset!(sa::pmc_host_api, world_time);
  offset!(sa::pmc_host_api, player_count);
  offset!(sa::pmc_host_api, permission_register);
  offset!(sa::pmc_host_api, command_tree);
  offset!(sa::pmc_host_api, inventory_stack_get);
  offset!(sa::pmc_host_api, inventory_stack_status);
  offset!(sa::pmc_plugin, name);
  offset!(sa::pmc_plugin, on_load);
  offset!(sa::pmc_plugin, on_unload);
  size!(ca::pmc_client_event);
  size!(ca::pmc_client_api);
  size!(ca::pmc_client_module);
  offset!(ca::pmc_client_event, player);
  offset!(ca::pmc_client_event, frame);
  offset!(ca::pmc_client_api, log);
  offset!(ca::pmc_client_api, frame_rect);
  offset!(ca::pmc_client_api, frame_text);
  offset!(ca::pmc_client_module, on_load);
  offset!(ca::pmc_client_module, on_unload);
  out.push(format!(
    "const PMC_PLUGIN_ABI_VERSION {}",
    sa::PMC_PLUGIN_ABI_VERSION
  ));
  out.push(format!(
    "const PMC_CLIENT_ABI_VERSION {}",
    ca::PMC_CLIENT_ABI_VERSION
  ));
  out
}

#[test]
fn layout_matches_c_header_values() {
  let expected = "\
sizeof pmc_command_suggestion_request 56
sizeof pmc_command_suggestion_list 16396
sizeof pmc_event 176
sizeof pmc_command 48
sizeof pmc_command_node 64
sizeof pmc_command_tree 80
sizeof pmc_player 144
sizeof pmc_entity 208
sizeof pmc_item 84
sizeof pmc_item_enchantment 68
sizeof pmc_item_stack 104
sizeof pmc_host_api 416
sizeof pmc_plugin 72
offsetof pmc_event block_x 48
offsetof pmc_event block 64
offsetof pmc_event block_id 80
offsetof pmc_event item 88
offsetof pmc_event entity_id 100
offsetof pmc_event entity_type 104
offsetof pmc_event entity_x 112
offsetof pmc_event killer_name 144
offsetof pmc_event damage_type 152
offsetof pmc_event damage_amount 160
offsetof pmc_event damage_direct_entity_id 168
offsetof pmc_player name 4
offsetof pmc_player x 72
offsetof pmc_player gamemode 104
offsetof pmc_player entity_id 112
offsetof pmc_player vx 120
offsetof pmc_entity type_id 8
offsetof pmc_entity type 12
offsetof pmc_entity name 76
offsetof pmc_entity x 144
offsetof pmc_entity health 168
offsetof pmc_entity age 172
offsetof pmc_entity vx 176
offsetof pmc_entity yaw 200
offsetof pmc_entity pitch 204
offsetof pmc_host_api log 16
offsetof pmc_host_api on 24
offsetof pmc_host_api server_version 72
offsetof pmc_host_api player_get 80
offsetof pmc_host_api entities 112
offsetof pmc_host_api data_dir 168
offsetof pmc_host_api schedule_async 200
offsetof pmc_host_api command_level 208
offsetof pmc_host_api world_time 224
offsetof pmc_host_api player_count 272
offsetof pmc_host_api permission_register 336
offsetof pmc_host_api command_tree 368
offsetof pmc_host_api inventory_stack_get 392
offsetof pmc_host_api inventory_stack_status 408
offsetof pmc_plugin name 8
offsetof pmc_plugin on_load 40
offsetof pmc_plugin on_unload 64
sizeof pmc_client_event 32
sizeof pmc_client_api 96
sizeof pmc_client_module 56
offsetof pmc_client_event player 16
offsetof pmc_client_event frame 24
offsetof pmc_client_api log 16
offsetof pmc_client_api frame_rect 80
offsetof pmc_client_api frame_text 88
offsetof pmc_client_module on_load 24
offsetof pmc_client_module on_unload 48
const PMC_PLUGIN_ABI_VERSION 1
const PMC_CLIENT_ABI_VERSION 1";
  let normalized: Vec<String> = lines()
    .into_iter()
    .map(|line| line.replace("sa::", "").replace("ca::", ""))
    .collect();
  for line in &normalized {
    println!("{line}");
  }
  assert_eq!(normalized.join("\n"), expected);
}
