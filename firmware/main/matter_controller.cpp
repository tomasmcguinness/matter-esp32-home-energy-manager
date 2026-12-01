#include "matter_controller.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_matter.h>
#include <esp_matter_controller_client.h>
#include <esp_matter_controller_console.h>
#include <esp_matter_controller_credentials_issuer.h>
#include <esp_matter_controller_pairing_command.h>
#include <esp_matter_controller_read_command.h>
#include <esp_matter_controller_subscribe_command.h>

#include "managers/device_manager.h"
#include "managers/node_manager.h"
#include "managers/subscription_manager.h"
#include "bounded_queue_filter.h"

#include <esp_mac.h>
#include <inet/UDPEndPointImpl.h>
#include "ws_server.h"
#include "value_cache.h"
#include "tariff.h"
#include "appliance_state.h"
#include "commodity_price.h"
#include "cJSON.h"

#include <app/server/Dnssd.h>
#include <controller/CHIPDeviceController.h>
#include <controller/DevicePairingDelegate.h>
#include <controller/OperationalCredentialsDelegate.h>
#include <credentials/CHIPCert.h>
#include <crypto/CHIPCryptoPAL.h>
#include <lib/core/CASEAuthTag.h>
#include <lib/core/TLV.h>
#include <lib/support/CHIPMem.h>
#include <lib/support/Span.h>
#include <platform/CHIPDeviceLayer.h>
#include <protocols/secure_channel/PASESession.h>
#include <setup_payload/ManualSetupPayloadParser.h>
#include <setup_payload/QRCodeSetupPayloadParser.h>
#include <setup_payload/SetupPayload.h>

#include "commands/pairing_command.h"

using namespace chip;
using namespace chip::app::Clusters;

static const char *TAG = "matter_controller";

static constexpr char kNodeIdCounterKey[] = "HEM_NodeIdCnt";
static constexpr char kNodeListKey[] = "HEM_NodeList";
static constexpr size_t kMaxNodes = 32;
static constexpr uint64_t kFirstDeviceNodeId = 1;

// Live attribute updates are coalesced and broadcast to WebSocket clients on
// this timer rather than per Matter report, bounding both frame count and
// client renders regardless of how chatty the meters are. Logging is unaffected
// (node_power_logger polls ValueCache directly).
static constexpr uint64_t kWsBroadcastPeriodUs = 1000000; // 1s
static esp_timer_handle_t s_ws_broadcast_timer = nullptr;

static constexpr uint32_t kDescriptorCluster = 0x001D;
static constexpr uint32_t kDescriptorDeviceTypeList = 0x0000;
static constexpr uint32_t kDescriptorServerList = 0x0001;
static constexpr uint32_t kDescriptorPartsList = 0x0003;
// Device Energy Management cluster. Its presence in an endpoint's ServerList is
// how we detect that a commissioned appliance supports DEM (deferrable load).
static constexpr uint32_t kClusterDeviceEnergyManagement = 0x0098;
static constexpr uint32_t kBasicInfoCluster = 0x0028;
static constexpr uint32_t kBasicInfoVendorName = 0x0002;
static constexpr uint32_t kBasicInfoProductName = 0x0004;
// Bridged Device Basic Information lives on each bridged endpoint and carries
// the human-readable name the bridge advertises for that child device.
static constexpr uint32_t kBridgedDeviceBasicInfoCluster = 0x0039;
static constexpr uint32_t kBridgedDeviceNodeLabel = 0x0005;

static void cache_attribute(uint64_t node_id,
                            const chip::app::ConcreteDataAttributePath &path,
                            chip::TLV::TLVReader *data);

static void on_ws_broadcast_timer(void *arg);

uint64_t matter_controller_allocate_node_id(void)
{
    uint64_t node_id = kFirstDeviceNodeId;
    size_t read_size = sizeof(node_id);
    chip::DeviceLayer::PersistedStorage::KeyValueStoreMgr().Get(kNodeIdCounterKey, &node_id, sizeof(node_id), &read_size);
    uint64_t next = node_id + 1;
    chip::DeviceLayer::PersistedStorage::KeyValueStoreMgr().Put(kNodeIdCounterKey, &next, sizeof(next));
    return node_id;
}

// ---------------------------------------------------------------------------
// Node list (persisted in NVS as a blob of uint64_t values)
// ---------------------------------------------------------------------------

static void node_list_add(uint64_t node_id)
{
    uint64_t list[kMaxNodes] = {};
    size_t read_size = sizeof(list);
    size_t count = 0;

    if (chip::DeviceLayer::PersistedStorage::KeyValueStoreMgr().Get(
            kNodeListKey, list, sizeof(list), &read_size) == CHIP_NO_ERROR)
    {
        count = read_size / sizeof(uint64_t);
    }

    if (count >= kMaxNodes)
    {
        ESP_LOGW(TAG, "Node list full, cannot add node 0x%llx", (unsigned long long)node_id);
        return;
    }
    list[count++] = node_id;
    chip::DeviceLayer::PersistedStorage::KeyValueStoreMgr().Put(
        kNodeListKey, list, count * sizeof(uint64_t));
}

static void node_list_remove(uint64_t node_id)
{
    uint64_t list[kMaxNodes] = {};
    size_t read_size = sizeof(list);

    if (chip::DeviceLayer::PersistedStorage::KeyValueStoreMgr().Get(
            kNodeListKey, list, sizeof(list), &read_size) != CHIP_NO_ERROR)
    {
        return;
    }
    size_t count = read_size / sizeof(uint64_t);
    size_t w = 0;
    for (size_t i = 0; i < count; i++)
    {
        if (list[i] != node_id)
            list[w++] = list[i];
    }
    chip::DeviceLayer::PersistedStorage::KeyValueStoreMgr().Put(
        kNodeListKey, list, w * sizeof(uint64_t));
}

// ---------------------------------------------------------------------------
// Blocking unpair
// ---------------------------------------------------------------------------

// Unpairing an *offline* device blocks until CHIP exhausts mDNS resolution and
// CASE retries, which can take ~45s or more. The waiter timeout below must stay
// comfortably above that, otherwise we abandon a request whose callback is still
// pending. The semaphore is persistent (never deleted) and the callback ignores
// abandoned requests, so a late callback is harmless either way -- but a timeout
// shorter than CHIP's own gives a needless "device can't be deleted" failure.
static constexpr uint32_t kRemoveNodeTimeoutMs = 90000;

// node_id sentinel meaning "no removal in flight" (real ids start at 1).
static constexpr uint64_t kNoRemoveInFlight = 0;

struct remove_node_ctx
{
    SemaphoreHandle_t done;       // created once, never deleted
    uint64_t          node_id;    // request the waiter is currently blocked on
    CHIP_ERROR        result;
};

static remove_node_ctx s_remove_ctx;

static void remove_node_cb(chip::NodeId remoteNodeId, CHIP_ERROR status)
{
    ESP_LOGI(TAG, "RemoveFabric complete for node 0x%llx: %" CHIP_ERROR_FORMAT,
             (unsigned long long)remoteNodeId, status.Format());
    if (status == CHIP_NO_ERROR)
    {
        node_list_remove(remoteNodeId);
    }
    // Only signal the waiter if it is still blocked on *this* request. A callback
    // that fires after the waiter timed out (offline device, slow CASE failure)
    // must not touch its state -- the persistent semaphore makes a stray give a
    // no-op that the next request drains.
    if ((uint64_t)remoteNodeId == s_remove_ctx.node_id)
    {
        s_remove_ctx.result = status;
        xSemaphoreGive(s_remove_ctx.done);
    }
}

esp_err_t matter_controller_remove_node(uint64_t node_id)
{
    if (s_remove_ctx.done == nullptr)
    {
        s_remove_ctx.done = xSemaphoreCreateBinary();
        if (s_remove_ctx.done == nullptr)
            return ESP_ERR_NO_MEM;
    }
    // Drain any stale give left by a previous timed-out request's late callback.
    while (xSemaphoreTake(s_remove_ctx.done, 0) == pdTRUE)
    {
    }

    s_remove_ctx.node_id = node_id;
    s_remove_ctx.result = CHIP_NO_ERROR;

    chip::DeviceLayer::PlatformMgr().LockChipStack();
    esp_err_t err = esp_matter::controller::matter_controller_client::get_instance()
                        .unpair((chip::NodeId)node_id, remove_node_cb);
    chip::DeviceLayer::PlatformMgr().UnlockChipStack();

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "unpair failed: 0x%x", err);
        s_remove_ctx.node_id = kNoRemoveInFlight; // no callback will come
        return err;
    }

    if (xSemaphoreTake(s_remove_ctx.done, pdMS_TO_TICKS(kRemoveNodeTimeoutMs)) != pdTRUE)
    {
        ESP_LOGE(TAG, "Remove node timed out");
        // Abandon: a later callback must not signal a freed/reused waiter. We
        // never delete the semaphore, so the late give is harmless.
        s_remove_ctx.node_id = kNoRemoveInFlight;
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t result = (s_remove_ctx.result == CHIP_NO_ERROR) ? ESP_OK : ESP_FAIL;
    s_remove_ctx.node_id = kNoRemoveInFlight;
    return result;
}

void matter_controller_forget_node(uint64_t node_id)
{
    ESP_LOGW(TAG, "Forgetting node 0x%llx locally (no RemoveFabric sent to device)",
             (unsigned long long)node_id);
    chip::DeviceLayer::PlatformMgr().LockChipStack();
    node_list_remove(node_id);
    chip::DeviceLayer::PlatformMgr().UnlockChipStack();
}

// ---------------------------------------------------------------------------
// Post-commissioning interrogation
// ---------------------------------------------------------------------------

static void on_interrogation_attr(uint64_t node_id,
                                  const chip::app::ConcreteDataAttributePath &path,
                                  chip::TLV::TLVReader *data,
                                  const chip::app::StatusIB &status)
{
    using namespace chip::Protocols::InteractionModel;
    if (!data || status.mStatus != Status::Success)
        return;

    if (path.mClusterId == kDescriptorCluster)
    {
        if (path.mAttributeId == kDescriptorPartsList)
        {
            chip::TLV::TLVType outer;
            if (data->EnterContainer(outer) != CHIP_NO_ERROR)
                return;
            while (data->Next() == CHIP_NO_ERROR)
            {
                uint16_t ep_id = 0;
                if (data->Get(ep_id) == CHIP_NO_ERROR)
                {
                    device_manager_add_endpoint(node_id, ep_id);
                    device_manager_add_endpoint_part(node_id, path.mEndpointId, ep_id);
                }
            }
            data->ExitContainer(outer);
        }
        else if (path.mAttributeId == kDescriptorServerList)
        {
            // ServerList enumerates the clusters this endpoint implements. We
            // only care whether Device Energy Management (0x0098) is present.
            device_manager_add_endpoint(node_id, path.mEndpointId);
            chip::TLV::TLVType outer;
            if (data->EnterContainer(outer) != CHIP_NO_ERROR)
                return;
            while (data->Next() == CHIP_NO_ERROR)
            {
                uint32_t cluster_id = 0;
                if (data->Get(cluster_id) == CHIP_NO_ERROR &&
                    cluster_id == kClusterDeviceEnergyManagement)
                {
                    device_manager_set_endpoint_dem(node_id, path.mEndpointId, true);
                }
            }
            data->ExitContainer(outer);
        }
        else if (path.mAttributeId == kDescriptorDeviceTypeList)
        {
            device_manager_add_endpoint(node_id, path.mEndpointId);
            chip::TLV::TLVType list_type;
            if (data->EnterContainer(list_type) != CHIP_NO_ERROR)
                return;
            while (data->Next() == CHIP_NO_ERROR)
            {
                chip::TLV::TLVType struct_type;
                if (data->EnterContainer(struct_type) != CHIP_NO_ERROR)
                    continue;
                uint32_t device_type = 0;
                while (data->Next() == CHIP_NO_ERROR)
                {
                    if (chip::TLV::TagNumFromTag(data->GetTag()) == 0)
                        data->Get(device_type);
                }
                data->ExitContainer(struct_type);
                if (device_type != 0)
                    device_manager_add_device_type(node_id, path.mEndpointId, device_type);
            }
            data->ExitContainer(list_type);
        }
    }
    else if (path.mClusterId == kBasicInfoCluster)
    {
        chip::CharSpan str;
        if (data->Get(str) != CHIP_NO_ERROR)
            return;
        if (path.mAttributeId == kBasicInfoVendorName)
            device_manager_set_vendor_name(node_id, str.data(), str.size());
        else if (path.mAttributeId == kBasicInfoProductName)
            device_manager_set_product_name(node_id, str.data(), str.size());
    }
    else if (path.mClusterId == kBridgedDeviceBasicInfoCluster &&
             path.mAttributeId == kBridgedDeviceNodeLabel)
    {
        // Per-endpoint: each bridged child carries its own NodeLabel.
        chip::CharSpan str;
        if (data->Get(str) == CHIP_NO_ERROR)
        {
            // Don't depend on the Descriptor read having created the endpoint first.
            device_manager_add_endpoint(node_id, path.mEndpointId);
            device_manager_set_endpoint_label(node_id, path.mEndpointId, str.data(), str.size());
        }
    }
}

static void on_interrogation_done(uint64_t node_id,
                                  const chip::Platform::ScopedMemoryBufferWithSize<chip::app::AttributePathParams> &,
                                  const chip::Platform::ScopedMemoryBufferWithSize<chip::app::EventPathParams> &)
{
    ESP_LOGI(TAG, "Interrogation complete for node 0x%llx", (unsigned long long)node_id);
    device_manager_log_structure(node_id);
    device_manager_resolve_parents(node_id);
    device_manager_persist();

    // Its endpoints are known now, so the subscription manager can tell whether the HEM needs it
    // (the worker drops the request if not). Without this a newly commissioned device waits for
    // the next sweep.
    enqueue_subscription(node_id);
}

static void interrogate_node(uint64_t node_id)
{
    device_manager_add_device(node_id);

    chip::Platform::ScopedMemoryBufferWithSize<chip::app::AttributePathParams> attr_paths;
    chip::Platform::ScopedMemoryBufferWithSize<chip::app::EventPathParams> event_paths;
    attr_paths.Alloc(4);
    if (!attr_paths.Get())
    {
        ESP_LOGE(TAG, "Failed to allocate attribute paths for interrogation");
        return;
    }

    // Descriptor cluster on all endpoints (wildcard), all attributes
    attr_paths[0] = chip::app::AttributePathParams(chip::kInvalidEndpointId, kDescriptorCluster, chip::kInvalidAttributeId);
    // BasicInformation VendorName and ProductName from endpoint 0
    attr_paths[1] = chip::app::AttributePathParams(0, kBasicInfoCluster, kBasicInfoVendorName);
    attr_paths[2] = chip::app::AttributePathParams(0, kBasicInfoCluster, kBasicInfoProductName);
    // BridgedDeviceBasicInformation NodeLabel on all endpoints (wildcard);
    // present only on bridged endpoints, which is exactly where we want it.
    attr_paths[3] = chip::app::AttributePathParams(chip::kInvalidEndpointId, kBridgedDeviceBasicInfoCluster, kBridgedDeviceNodeLabel);

    chip::DeviceLayer::PlatformMgr().LockChipStack();
    auto *cmd = new esp_matter::controller::read_command(
        node_id,
        std::move(attr_paths),
        std::move(event_paths),
        on_interrogation_attr,
        on_interrogation_done,
        nullptr);
    if (cmd)
        cmd->send_command();
    chip::DeviceLayer::PlatformMgr().UnlockChipStack();
}

// ---------------------------------------------------------------------------
// Blocking on-network commissioning
// ---------------------------------------------------------------------------

struct commission_ctx
{
    SemaphoreHandle_t done;
    CHIP_ERROR result;
};

static commission_ctx s_commission_ctx;

static void on_commissioning_success_callback(ScopedNodeId peer_id)
{
    ESP_LOGI(TAG, "Commissioning succeeded for node 0x%llx", (unsigned long long)peer_id.GetNodeId());
    s_commission_ctx.result = CHIP_NO_ERROR;
    xSemaphoreGive(s_commission_ctx.done);
}

static void on_commissioning_failure_callback(ScopedNodeId peer_id,
                                              CHIP_ERROR error,
                                              chip::Controller::CommissioningStage stage,
                                              std::optional<chip::Credentials::AttestationVerificationResult> additional_err_info)
{
    ESP_LOGE(TAG, "Commissioning failed for node 0x%llx: %" CHIP_ERROR_FORMAT, (unsigned long long)peer_id.GetNodeId(), error.Format());
    s_commission_ctx.result = error;
    xSemaphoreGive(s_commission_ctx.done);
}

esp_err_t matter_controller_commission_on_network(const char *onboarding_payload, uint64_t *node_id_out)
{
    chip::SetupPayload payload;
    CHIP_ERROR parse_err;

    if (strncmp(onboarding_payload, "MT:", 3) == 0)
    {
        parse_err = chip::QRCodeSetupPayloadParser(onboarding_payload).populatePayload(payload);
    }
    else
    {
        parse_err = chip::ManualSetupPayloadParser(onboarding_payload).populatePayload(payload);
    }

    if (parse_err != CHIP_NO_ERROR)
    {
        ESP_LOGE(TAG, "Failed to parse onboarding payload: %" CHIP_ERROR_FORMAT, parse_err.Format());
        return ESP_ERR_INVALID_ARG;
    }

    s_commission_ctx.done = xSemaphoreCreateBinary();
    s_commission_ctx.result = CHIP_NO_ERROR;
    if (!s_commission_ctx.done)
    {
        return ESP_ERR_NO_MEM;
    }

    chip::NodeId node_id = matter_controller_allocate_node_id();

    home_energy_manager::controller::pairing_command_callbacks_t callbacks = {
        .commissioning_success_callback = on_commissioning_success_callback,
        .commissioning_failure_callback = on_commissioning_failure_callback};

    home_energy_manager::controller::pairing_command::get_instance().set_callbacks(callbacks);

    ESP_LOGI(TAG, "Attempting to commission node %llu", node_id);
    ESP_LOGI(TAG, "SetupCode %u", payload.setUpPINCode);
    if (payload.discriminator.IsShortDiscriminator())
    {
        ESP_LOGI(TAG, "Discriminator: %u (short)", payload.discriminator.GetShortValue());
    }
    else
    {
        ESP_LOGI(TAG, "Discriminator: %u (long)", payload.discriminator.GetLongValue());
    }

    chip::DeviceLayer::PlatformMgr().LockChipStack();
    home_energy_manager::controller::pairing_command::get_instance().pairing_on_network(node_id, payload.setUpPINCode);
    //home_energy_manager::controller::pairing_command::get_instance().pairing_code(node_id, onboarding_payload);
    chip::DeviceLayer::PlatformMgr().UnlockChipStack();

    if (xSemaphoreTake(s_commission_ctx.done, pdMS_TO_TICKS(60000)) != pdTRUE)
    {
        ESP_LOGE(TAG, "Commissioning timed out");
        vSemaphoreDelete(s_commission_ctx.done);
        return ESP_ERR_TIMEOUT;
    }

    CHIP_ERROR result = s_commission_ctx.result;
    vSemaphoreDelete(s_commission_ctx.done);

    if (result == CHIP_NO_ERROR)
    {
        if (node_id_out)
            *node_id_out = (uint64_t)node_id;
        node_list_add(node_id);
        interrogate_node(node_id);
        return ESP_OK;
    }

    return ESP_FAIL;
}

// ---------------------------------------------------------------------------
// Public re-interrogation
// ---------------------------------------------------------------------------

esp_err_t matter_controller_interrogate_node(uint64_t node_id)
{
    // Clear stale endpoints so removed endpoints don't persist after re-interview
    //
    device_manager_clear_device_endpoints(node_id);
    interrogate_node(node_id);
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// Startup
// ---------------------------------------------------------------------------

static void app_event_cb(const chip::DeviceLayer::ChipDeviceEvent *event, intptr_t)
{
    if (event->Type == chip::DeviceLayer::DeviceEventType::kCommissioningComplete)
    {
        ESP_LOGI(TAG, "kCommissioningComplete");
    }
}

// Every UDP packet CHIP receives is posted to its event queue from the lwIP thread, and a full queue
// aborts. CHIP's ESP32 platform only installs its filter from the Wi-Fi handler, so on Ethernet there
// is none unless we set it. Must run before esp_matter::start(), which opens the UDP endpoints.
static void install_udp_queue_filter(void)
{
#ifdef CONFIG_ENABLE_ENDPOINT_QUEUE_FILTER
    static_assert(BoundedQueueFilter::kMaxQueuedPackets + 16 <= CONFIG_MAX_EVENT_QUEUE_SIZE,
                  "UDP packets must leave room in the CHIP event queue for everything else that posts to it");

    static BoundedQueueFilter s_filter;

    // The MAC CHIP's minimal mDNS derives the hostname from on an Ethernet build.
    uint8_t mac[6];
    char hostname[13];
    esp_err_t err = esp_read_mac(mac, ESP_MAC_ETH);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "UDP queue filter not installed: %s", esp_err_to_name(err));
        return;
    }
    snprintf(hostname, sizeof(hostname), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    if (s_filter.SetMdnsHostName(chip::CharSpan(hostname, 12)) != CHIP_NO_ERROR)
    {
        ESP_LOGE(TAG, "UDP queue filter not installed: hostname rejected");
        return;
    }
    chip::Inet::UDPEndPointImpl::SetQueueFilter(&s_filter);
    ESP_LOGI(TAG, "UDP queue filter installed for host %s", hostname);
#endif
}

esp_err_t matter_controller_start(void)
{
    install_udp_queue_filter();

#if CONFIG_ENABLE_CHIP_SHELL
    esp_matter::console::diagnostics_register_commands();
    esp_matter::console::wifi_register_commands();
    esp_matter::console::factoryreset_register_commands();
    esp_matter::console::controller_register_commands();
    esp_matter::console::init();
#endif

    esp_err_t err = esp_matter::start(app_event_cb);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_matter::start failed: 0x%x", err);
        return err;
    }

    chip::DeviceLayer::PlatformMgr().LockChipStack();
    err = esp_matter::controller::matter_controller_client::get_instance().init(112233, 1, 5580);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Controller init failed: 0x%x", err);
        chip::DeviceLayer::PlatformMgr().UnlockChipStack();
        return err;
    }

    err = esp_matter::controller::matter_controller_client::get_instance().setup_commissioner();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Commissioner setup failed: 0x%x", err);
        chip::DeviceLayer::PlatformMgr().UnlockChipStack();
        return err;
    }

    chip::DeviceLayer::PlatformMgr().UnlockChipStack();

    if (!s_ws_broadcast_timer) {
        esp_timer_create_args_t ws_args = {
            .callback = on_ws_broadcast_timer,
            .arg      = nullptr,
            .name     = "ws_attr_batch",
        };
        err = esp_timer_create(&ws_args, &s_ws_broadcast_timer);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ws broadcast timer create failed: 0x%x", err);
            return err;
        }
        err = esp_timer_start_periodic(s_ws_broadcast_timer, kWsBroadcastPeriodUs);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ws broadcast timer start failed: 0x%x", err);
            return err;
        }
    }

    ESP_LOGI(TAG, "Matter controller started");
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// Attribute reports
//
// Subscriptions themselves are managed by managers/subscription_manager.cpp; every subscription it
// creates delivers its reports here.
// ---------------------------------------------------------------------------

void matter_controller_attribute_data_cb(uint64_t node_id,
                                 const chip::app::ConcreteDataAttributePath &path,
                                 chip::TLV::TLVReader *data,
                                 const chip::app::StatusIB &status)
{
    using namespace chip::Protocols::InteractionModel;

    if (!data || status.mStatus != Status::Success)
        return;

    // Cache + broadcast the attributes the UI consumes: ElectricalPowerMeasurement
    // (voltage/current/power) and the Power Source battery state of charge.
    //
    if (path.mClusterId == ElectricalPowerMeasurement::Id || path.mClusterId == PowerSource::Id) {
        cache_attribute(node_id, path, data);
    }
    else if (path.mClusterId == CommodityTariff::Id) {
        tariff_on_attribute(node_id, path, data);
    }
    else if (path.mClusterId == CommodityPrice::Id) {
        commodity_price_on_attribute(node_id, path, data);
    }
    else if (path.mClusterId == OperationalState::Id || path.mClusterId == DishwasherMode::Id ||
             path.mClusterId == LaundryWasherMode::Id || path.mClusterId == BridgedDeviceBasicInformation::Id) {
        appliance_state_on_attribute(node_id, path, data);
    }

    return;
}

void matter_controller_event_data_cb(uint64_t node_id,
                                     const chip::app::EventHeader &header,
                                     chip::TLV::TLVReader *data,
                                     const chip::app::StatusIB *status)
{
    if (!data || (status && status->mStatus != chip::Protocols::InteractionModel::Status::Success))
        return;

    if (header.mPath.mClusterId == CommodityPrice::Id) {
        commodity_price_on_event(node_id, header, data);
    }
}

// Persist the latest value of a subscribed attribute into the ValueCache.
// Deliberately cluster/attribute-generic: the cache and the UI key purely off
// cluster+attribute ids, so adding a new attribute path to the subscription is
// enough to surface it. WebSocket clients are updated by on_ws_broadcast_timer,
// which coalesces the whole cache into one `attribute_batch` frame; node_power_logger
// polls the cache on its own timer for per-minute averages. Neither hangs off the
// report cadence here.
static void cache_attribute(uint64_t node_id,
                            const chip::app::ConcreteDataAttributePath &path,
                            chip::TLV::TLVReader *data)
{
    ESP_LOGI(TAG, "Received attribute update for node 0x%016llX, endpoint 0x%04X, cluster 0x%04X, attribute 0x%04X", node_id, path.mEndpointId, path.mClusterId, path.mAttributeId);

    // NULL means the device has no value to give (SoC unknown, meter unreadable),
    // so the one we hold is no longer current.
    if (data->GetType() == chip::TLV::kTLVType_Null) {
        ValueCache::instance().invalidate(node_id, path.mEndpointId, path.mClusterId, path.mAttributeId);
        return;
    }

    // TLVReader::Get(int64_t&) only accepts signed-integer element types; an
    // unsigned-encoded attribute (e.g. BatPercentRemaining, a uint8) would
    // return CHIP_ERROR_WRONG_TLV_TYPE and be silently dropped. Branch on the
    // TLV type and read unsigned values via the uint64_t overload. All attributes
    // we cache fit comfortably in int64_t, so the cast is safe.
    //
    int64_t raw_value = 0;
    switch (data->GetType()) {
    case chip::TLV::kTLVType_SignedInteger:
        if (data->Get(raw_value) != CHIP_NO_ERROR) {
            return;
        }
        break;
    case chip::TLV::kTLVType_UnsignedInteger: {
        uint64_t u = 0;
        if (data->Get(u) != CHIP_NO_ERROR) {
            return;
        }
        raw_value = static_cast<int64_t>(u);
        break;
    }
    default:
        // Not an integer we cache; ignore the update.
        return;
    }

    ESP_LOGI(TAG, "Caching value %lld for node 0x%016llX, endpoint 0x%04X, cluster 0x%04X, attribute 0x%04X", raw_value, node_id, path.mEndpointId, path.mClusterId, path.mAttributeId);
    
    ValueCache::instance().put(node_id, path.mEndpointId, path.mClusterId, path.mAttributeId, raw_value);
}

// Coalesce the whole ValueCache into a single `attribute_batch` WebSocket frame.
// Runs on s_ws_broadcast_timer so the UI sees a bounded update rate (one frame per
// period) instead of one frame per Matter report. An entry whose value has been dropped
// carries value null, so pages stop showing it as live. Skips the broadcast when there
// is nothing to send.
static void on_ws_broadcast_timer(void *arg)
{
    std::vector<ValueCacheEntry> entries = ValueCache::instance().snapshot();

    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "type", "attribute_batch");
    cJSON *data = cJSON_AddArrayToObject(root, "data");

    size_t sent = 0;
    for (const ValueCacheEntry &e : entries) {
        if (!e.valid && e.last_update_unix == 0) continue; // seeded, never reported
        cJSON *item = cJSON_CreateObject();
        if (!item) continue;
        cJSON_AddNumberToObject(item, "nodeId", (double)e.node_id);
        cJSON_AddNumberToObject(item, "endpointId", e.endpoint_id);
        cJSON_AddNumberToObject(item, "clusterId", e.cluster_id);
        cJSON_AddNumberToObject(item, "attributeId", e.attribute_id);
        if (e.valid) cJSON_AddNumberToObject(item, "value", (double)e.value);
        else         cJSON_AddNullToObject(item, "value");
        cJSON_AddItemToArray(data, item);
        sent++;
    }

    if (sent > 0) {
        char *json = cJSON_PrintUnformatted(root);
        if (json) {
            ws_server_broadcast(json, strlen(json));
            cJSON_free(json);
        }
    }

    cJSON_Delete(root);
}

void matter_controller_seed_value_cache(void)
{
    static constexpr size_t kMaxSensors = 32;
    uint64_t node_ids[kMaxSensors];
    uint16_t endpoint_ids[kMaxSensors];
    size_t count = device_manager_get_electrical_sensor_endpoints(node_ids, endpoint_ids, kMaxSensors);

    // Pre-populate one (invalid) entry per attribute we subscribe to, so the
    // cache shape mirrors the loaded device structure before any report arrives.
    //
    for (size_t i = 0; i < count; i++)
    {
        ValueCache::instance().seed(node_ids[i], endpoint_ids[i], ElectricalPowerMeasurement::Id, ElectricalPowerMeasurement::Attributes::Voltage::Id);
        ValueCache::instance().seed(node_ids[i], endpoint_ids[i], ElectricalPowerMeasurement::Id, ElectricalPowerMeasurement::Attributes::ActiveCurrent::Id);
        ValueCache::instance().seed(node_ids[i], endpoint_ids[i], ElectricalPowerMeasurement::Id, ElectricalPowerMeasurement::Attributes::ActivePower::Id);
    }

    ESP_LOGI(TAG, "Seeded value cache for %u electrical sensor endpoint(s)", (unsigned)count);
}

// ---------------------------------------------------------------------------
// Subscriptions (see managers/subscription_manager.h)
// ---------------------------------------------------------------------------

esp_err_t matter_controller_subscribe(void)
{
    return subscription_manager_start();
}

esp_err_t matter_controller_subscribe_node(uint64_t node_id)
{
    return enqueue_subscription(node_id);
}

// ---------------------------------------------------------------------------
// Factory reset
// ---------------------------------------------------------------------------

esp_err_t matter_factory_reset(void)
{
    device_manager_clear();
    node_manager_clear();

    chip::DeviceLayer::PlatformMgr().LockChipStack();
    chip::Server::GetInstance().ScheduleFactoryReset();
    chip::DeviceLayer::PlatformMgr().UnlockChipStack();
    return ESP_OK;
}
