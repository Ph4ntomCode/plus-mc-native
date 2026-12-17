package org.plusmc.bridge.api;

/**
 * Minimal +MC bridge-only plugin contract.
 *
 * <p>This is not Bukkit or Paper's Plugin API. It exists to exercise isolated
 * class loading and lifecycle ordering while the server-facing Paper API and
 * native event bridge are still unimplemented.
 */
public interface PluginEntrypoint {
    default void onLoad() throws Exception {}

    void onEnable() throws Exception;

    default void onDisable() throws Exception {}
}
