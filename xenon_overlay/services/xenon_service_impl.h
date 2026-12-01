#ifndef XENON_OVERLAY_SERVICES_XENON_SERVICE_IMPL_H_
#define XENON_OVERLAY_SERVICES_XENON_SERVICE_IMPL_H_

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "base/values.h"
#include "build/buildflag.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "mojo/public/cpp/bindings/receiver_set.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "services/network/public/cpp/shared_url_loader_factory.h"
#include "services/network/public/cpp/simple_url_loader.h"
#include "xenon_overlay/buildflags/buildflags.h"
#include "xenon_overlay/public/mojom/xenon_ipc.mojom.h"
#include "xenon_overlay/public/mojom/xenon_permission_check.mojom.h"
#include "xenon_overlay/public/mojom/xenon_service.mojom.h"
#include "xenon_overlay/public/mojom/xenon_utility_process.mojom.h"

#if BUILDFLAG(ENABLE_XENON_ASSOCIATED_SIDE)
#include "mojo/public/cpp/bindings/associated_receiver.h"
#endif

namespace xenon {

class XenonNodeExecutor;
class XenonChildProcessBridge;
class XenonNetPipeBridge;
namespace ipc {
class XenonIpcMainContainer;
}

class XenonServiceImpl : public mojom::XenonMainService,
                         public ipc::mojom::ElectronPermissionCheck,
                         public ipc::mojom::NodeAddonHost,
                         public ipc::mojom::UtilityProcessService
#if BUILDFLAG(ENABLE_XENON_ASSOCIATED_SIDE)
    ,
                         public mojom::XenonAssociatedSide
#endif
{
 public:
  explicit XenonServiceImpl(
      mojo::PendingReceiver<mojom::XenonMainService> receiver);
  explicit XenonServiceImpl(
      mojo::PendingReceiver<ipc::mojom::UtilityProcessService> receiver);
  ~XenonServiceImpl() override;
  void SetNativeRetirementHooks(
      base::RepeatingCallback<base::OnceClosure()> acquire_keepalive,
      base::RepeatingCallback<void(std::string)> stalled);
  void SetUtilityExitHandler(base::RepeatingCallback<void(int)> handler);
  void Start(
      ipc::mojom::UtilityProcessBootstrapPtr config,
      mojo::PendingRemote<ipc::mojom::UtilityProcessServiceObserver> observer,
      ipc::mojom::UtilityProcessService::StartCallback callback) override;
  void Shutdown(int32_t exit_code) override;

  void Initialize(mojo::PendingRemote<network::mojom::URLLoaderFactory>
                      url_loader_factory) override;
  void Ping(PingCallback callback) override;
  void BindAssociatedSide(
      mojo::PendingAssociatedReceiver<mojom::XenonAssociatedSide> receiver)
      override;
  void SetBrowserObserver(
      mojo::PendingRemote<mojom::XenonBrowserObserver> observer) override;
  void BindElectronPermissionCheck(
      const std::string& container_id,
      mojo::PendingReceiver<ipc::mojom::ElectronPermissionCheck> receiver)
      override;
  void Check(
      base::Value request,
      ipc::mojom::ElectronPermissionCheck::CheckCallback callback) override;
  void DispatchElectronPermissionRequest(const std::string& container_id,
                                         base::Value request) override;
  void SetNodeAddonObserver(
      const std::string& context_id,
      int32_t client_id,
      mojo::PendingRemote<mojom::NodeAddonObserver> observer) override;
  void BindNodeAddonHost(
      const std::string& context_id,
      const std::string& endpoint_id,
      mojo::PendingReceiver<ipc::mojom::NodeAddonHost> receiver,
      mojo::PendingRemote<ipc::mojom::IpcRenderer> callback_renderer) override;
  void InitializeNodeAddonRuntime(
      const std::string& context_id,
      const std::string& runtime_directory,
      const std::string& app_path,
      std::vector<ipc::mojom::IpcArchivePublicKeyPtr> archive_public_keys)
      override;
  void DispatchElectronWindowEvent(int32_t window_id,
                                   const std::string& event_name,
                                   base::Value arguments) override;
  void FilterElectronKeyboardEvent(
      const std::string& container_id,
      int32_t window_id,
      base::Value input,
      FilterElectronKeyboardEventCallback callback) override;
  void DispatchElectronAppEvent(const std::string& container_id,
                                const std::string& event_name,
                                base::Value arguments) override;
  void InitializeElectronIpc(ipc::mojom::IpcMainConfigPtr config,
                             InitializeElectronIpcCallback callback) override;
  void AttachElectronMainInspector(
      const std::string& container_id,
      mojo::PendingReceiver<mojom::XenonMainInspectorSession> session,
      mojo::PendingRemote<mojom::XenonMainInspectorClient> client) override;
  void RegisterElectronIpcRenderer(
      const std::string& container_id,
      const std::string& endpoint_id,
      mojo::PendingRemote<ipc::mojom::IpcRenderer> renderer,
      int32_t process_id,
      int32_t frame_id,
      int32_t window_id,
      const std::string& document_url,
      bool is_main_frame,
      RegisterElectronIpcRendererCallback callback) override;
  void UpdateElectronIpcRendererFrame(const std::string& container_id,
                                      const std::string& endpoint_id,
                                      const std::string& document_url) override;
  void RegisterElectronIpcServiceWorker(
      const std::string& container_id,
      const std::string& endpoint_id,
      mojo::PendingRemote<ipc::mojom::IpcRenderer> renderer,
      int32_t process_id,
      ipc::mojom::IpcServiceWorkerInfoPtr identity) override;
  void RemoveElectronIpcRenderer(const std::string& container_id,
                                 const std::string& endpoint_id) override;
  void ElectronIpcSend(const std::string& container_id,
                       const std::string& endpoint_id,
                       const std::string& channel,
                       base::Value arguments) override;
  void ElectronIpcPostMessage(const std::string& container_id,
                              const std::string& endpoint_id,
                              const std::string& channel,
                              blink::TransferableMessage message) override;
  void ElectronIpcInvoke(const std::string& container_id,
                         const std::string& endpoint_id,
                         const std::string& channel,
                         base::Value arguments,
                         ElectronIpcInvokeCallback callback) override;
  void ElectronIpcSendSync(const std::string& container_id,
                           const std::string& endpoint_id,
                           const std::string& channel,
                           base::Value arguments,
                           ElectronIpcSendSyncCallback callback) override;

  // N-API / Node Addon testing methods
  void HandleElectronProtocol(const std::string& container_id,
                              const std::string& partition,
                              const std::string& request_id,
                              base::Value request,
                              HandleElectronProtocolCallback callback) override;
  void CancelElectronProtocol(const std::string& container_id,
                              const std::string& request_id) override;
  void HandleElectronWebRequest(
      const std::string& container_id,
      base::Value request,
      HandleElectronWebRequestCallback callback) override;
  void CancelElectronWebRequest(const std::string& container_id,
                                const std::string& request_id) override;
  void ReleaseElectronWebRequestRegistration(
      const std::string& container_id,
      const std::string& registration_id) override;

  void LoadAddon(const std::string& context_id,
                 const std::string& path,
                 LoadAddonCallback callback) override;
  void InspectExport(const std::string& context_id,
                     const std::string& module_path,
                     const std::string& export_path,
                     InspectExportCallback callback) override;
  void ConstructExport(const std::string& context_id,
                       int32_t client_id,
                       const std::string& module_path,
                       const std::string& export_path,
                       std::vector<mojom::NodeInvokeArgPtr> args,
                       ConstructExportCallback callback) override;
  void InvokeInstance(const std::string& context_id,
                      int32_t client_id,
                      const std::string& module_path,
                      int32_t instance_id,
                      const std::string& method_name,
                      std::vector<mojom::NodeInvokeArgPtr> args,
                      InvokeInstanceCallback callback) override;
  void GetInstanceProperty(const std::string& context_id,
                           const std::string& module_path,
                           int32_t instance_id,
                           const std::string& property_name,
                           GetInstancePropertyCallback callback) override;
  void SetInstanceProperty(const std::string& context_id,
                           const std::string& module_path,
                           int32_t instance_id,
                           const std::string& property_name,
                           base::Value value,
                           SetInstancePropertyCallback callback) override;
  void ReleaseInstance(const std::string& context_id,
                       const std::string& module_path,
                       int32_t instance_id) override;
  void InvokeFunction(const std::string& context_id,
                      int32_t client_id,
                      const std::string& module_path,
                      const std::string& function_name,
                      std::vector<mojom::NodeInvokeArgPtr> args,
                      InvokeFunctionCallback callback) override;
  void GetExportProperty(const std::string& context_id,
                         const std::string& module_path,
                         const std::string& object_path,
                         const std::string& property_name,
                         GetExportPropertyCallback callback) override;
  void SetExportProperty(const std::string& context_id,
                         const std::string& module_path,
                         const std::string& object_path,
                         const std::string& property_name,
                         base::Value value,
                         SetExportPropertyCallback callback) override;
  void InvokeMany(const std::string& context_id,
                  const std::string& module_path,
                  std::vector<mojom::NodeInvokeCallPtr> calls,
                  InvokeManyCallback callback) override;

  // ipc::mojom::NodeAddonHost. These receivers connect renderers directly to
  // this Utility sequence, keeping Browser UI out of synchronous N-API calls.
  void RequireNodeModuleSync(const std::string& module_path,
                             RequireNodeModuleSyncCallback callback) override;
  void InspectNodeExportSync(const std::string& module_path,
                             const std::string& export_path,
                             InspectNodeExportSyncCallback callback) override;
  void InvokeNodeExportSync(const std::string& module_path,
                            const std::string& function_name,
                            base::Value arguments,
                            InvokeNodeExportSyncCallback callback) override;
  void ConstructNodeExportSync(
      const std::string& module_path,
      const std::string& export_path,
      base::Value arguments,
      base::Value prototype_properties,
      ConstructNodeExportSyncCallback callback) override;
  void InvokeNodeInstanceSync(const std::string& module_path,
                              int32_t instance_id,
                              const std::string& method_name,
                              base::Value arguments,
                              const std::string& owner_token,
                              InvokeNodeInstanceSyncCallback callback) override;
  void InspectNodeInstanceMemberSync(
      const std::string& module_path,
      int32_t instance_id,
      const std::string& property_name,
      const std::string& owner_token,
      InspectNodeInstanceMemberSyncCallback callback) override;
  void ReleaseNodeInstance(const std::string& module_path,
                           int32_t instance_id,
                           const std::string& owner_token) override;
  void AwaitNodePromise(uint64_t pending_promise_id,
                        AwaitNodePromiseCallback callback) override;

#if BUILDFLAG(ENABLE_XENON_ASSOCIATED_SIDE)
  void PingAssociated(PingAssociatedCallback callback) override;
#endif

 private:
  friend class XenonServiceImplTestPeer;

  // Consumes service-owned arguments; the renderer already snapshotted them
  // before Mojo dispatch. Moving preserves nested BLOB storage.
  static std::vector<mojom::NodeInvokeArgPtr> TakeNodeInvokeArgs(
      base::Value arguments);

  void ConstructExportWithPrototype(const std::string& context_id,
                                    int32_t client_id,
                                    const std::string& module_path,
                                    const std::string& export_path,
                                    std::vector<mojom::NodeInvokeArgPtr> args,
                                    base::DictValue prototype_properties,
                                    ConstructExportCallback callback);
  struct PendingIpcSend {
    std::string endpoint_id;
    std::string channel;
    base::Value arguments;
  };
  struct PendingIpcInvoke {
    std::string endpoint_id;
    std::string channel;
    base::Value arguments;
    ElectronIpcInvokeCallback callback;
  };
  struct PendingIpcPostMessage {
    std::string endpoint_id;
    std::string channel;
    blink::TransferableMessage message;
  };
  using PendingIpcCall =
      std::variant<PendingIpcSend, PendingIpcInvoke, PendingIpcPostMessage>;

  void MarkElectronIpcReady(const std::string& container_id);
  void FlushPendingElectronIpc(const std::string& container_id);
  bool IsElectronIpcReady(const std::string& container_id) const;
  using NodeClientKey = std::pair<std::string, int32_t>;
  using RendererEndpointKey = std::pair<std::string, std::string>;
  struct NodeAddonConnection {
    std::string context_id;
    int32_t client_id;
    uint64_t owner;
  };

  XenonNodeExecutor* EnsureNodeExecutor(const std::string& context_id);
  void RetireContext(const std::string& context_id);
  void RetireContext(const std::string& context_id,
                     std::unique_ptr<ipc::XenonIpcMainContainer> failed);
  void MaybeCompleteUtilityExit();
  void CreateUtilityNetworkFactory(
      const std::string& partition,
      mojo::PendingRemote<ipc::mojom::ElectronNetworkHeadersObserver> headers,
      base::OnceCallback<
          void(mojo::PendingRemote<network::mojom::URLLoaderFactory>,
               std::string)> callback);
  bool GetUtilityNetworkOnline(bool* online, std::string* error);
  XenonNodeExecutor* GetNodeExecutor(const std::string& context_id);
  void OnNodeAddonHostDisconnected();
  void OnNodeCallbackRendererDisconnected(const NodeClientKey& client_key,
                                          uint64_t owner);
  void EnsureAddonLoaded(
      const std::string& context_id,
      const std::string& path,
      base::OnceCallback<void(bool success, const std::string& error)> done);
  void OnNodeCallback(const std::string& context_id,
                      int32_t client_id,
                      int32_t callback_id,
                      std::vector<base::Value> args,
                      base::Value receiver);
  void OnNodeCallbackReleased(const std::string& context_id,
                              int32_t client_id,
                              int32_t callback_id);
  void OnNodeAddonObserverDisconnected(const std::string& context_id,
                                       int32_t client_id);
  void FlushPendingNodeCallbacks(const std::string& context_id,
                                 int32_t client_id);
  void HandleRendererNodeAddonInvoke(const std::string& context_id,
                                     const std::string& endpoint_id,
                                     const std::string& channel,
                                     base::Value arguments,
                                     ElectronIpcInvokeCallback callback);
  int32_t GetOrCreateRendererNodeClient(const std::string& context_id,
                                        const std::string& endpoint_id);
  uint64_t GetNodeInstanceOwner(const std::string& context_id,
                                int32_t client_id) const;
  void ReleaseRendererNodeOwner(const NodeClientKey& client_key);
  void RemoveRendererNodeClient(const std::string& context_id,
                                const std::string& endpoint_id);
  XenonNetPipeBridge* EnsureNetPipeBridge();
  void HandleMainNetPipeMessage(const std::string& container_id,
                                const std::string& channel,
                                base::Value payload);
  void DispatchMainNetPipeEvent(const std::string& container_id,
                                const std::string& channel,
                                base::Value arguments);
  bool HandleNetPipeMessage(const std::string& container_id,
                            const std::string& endpoint_id,
                            const std::string& channel,
                            const base::Value& arguments);
  void DispatchNetPipeEvent(const std::string& container_id,
                            const std::string& endpoint_id,
                            const std::string& channel,
                            base::Value payload);

  base::Value CallChildProcess(const std::string& container_id,
                               const std::string& endpoint_id,
                               const base::DictValue& request);
  void DispatchChildProcessEvent(const std::string& container_id,
                                 const std::string& endpoint_id,
                                 base::Value event);
  void DeliverChildProcessEvent(const std::string& container_id,
                                const std::string& endpoint_id,
                                base::Value event);

  mojo::Receiver<mojom::XenonMainService> receiver_;
  mojo::ReceiverSet<ipc::mojom::ElectronPermissionCheck, std::string>
      permission_check_receivers_;
  mojo::Receiver<ipc::mojom::UtilityProcessService> utility_receiver_{this};
  mojo::Remote<ipc::mojom::UtilityProcessServiceObserver> utility_observer_;
  ipc::mojom::UtilityProcessBootstrapPtr utility_bootstrap_;
  base::RepeatingCallback<void(int)> utility_exit_handler_;
  std::optional<int> utility_exit_code_;
  bool utility_exit_completed_ = false;
  mojo::ReceiverSet<ipc::mojom::NodeAddonHost, NodeAddonConnection>
      node_addon_host_receivers_;
#if BUILDFLAG(ENABLE_XENON_ASSOCIATED_SIDE)
  mojo::AssociatedReceiver<mojom::XenonAssociatedSide> associated_receiver_{
      this};
#endif
#if BUILDFLAG(ENABLE_XENON_BROWSER_OBSERVER)
  mojo::Remote<mojom::XenonBrowserObserver> browser_observer_;
#endif
  scoped_refptr<network::SharedURLLoaderFactory> url_loader_factory_;

  // Each Electron container owns an independent N-API isolate and module /
  // instance cache. Declared before ipcMain containers so the executors are
  // destroyed last (containers may still hold Unlocker callbacks during
  // teardown).
  std::map<std::string, std::unique_ptr<XenonNodeExecutor>> node_executors_;
  std::set<std::string> retiring_contexts_;
  base::RepeatingCallback<base::OnceClosure()> acquire_native_keepalive_;
  base::RepeatingCallback<void(std::string)> native_retirement_stalled_;
  const std::string archive_key_namespace_;
  std::unique_ptr<XenonChildProcessBridge> child_process_bridge_;
  std::unique_ptr<XenonNetPipeBridge> net_pipe_bridge_;
  std::map<std::string, std::unique_ptr<ipc::XenonIpcMainContainer>>
      ipc_main_containers_;
  std::set<std::string> ipc_main_ready_containers_;
  std::map<std::string, std::deque<PendingIpcCall>> pending_ipc_calls_;
  std::map<NodeClientKey, mojo::Remote<mojom::NodeAddonObserver>>
      node_addon_observers_;
  struct PendingNodeCallback {
    int32_t callback_id;
    std::vector<base::Value> args;
    base::Value receiver;
  };
  std::map<NodeClientKey, std::deque<PendingNodeCallback>>
      pending_node_callbacks_;
  // Renderer-native callback scopes use negative ids so they cannot collide
  // with the positive ids allocated by WebUI Node controllers.
  std::map<RendererEndpointKey, int32_t> renderer_node_clients_;
  std::map<NodeClientKey, std::string> renderer_node_endpoints_;
  std::map<NodeClientKey, uint64_t> renderer_node_owners_;
  std::map<NodeClientKey, mojo::ReceiverId> renderer_node_receivers_;
  std::map<NodeClientKey, mojo::Remote<ipc::mojom::IpcRenderer>>
      node_callback_renderers_;
  uint64_t next_node_instance_owner_ = 1;
  int32_t next_renderer_node_client_id_ = -1;

  base::WeakPtrFactory<XenonServiceImpl> weak_factory_{this};
};

}  // namespace xenon

#endif  // XENON_OVERLAY_SERVICES_XENON_SERVICE_IMPL_H_
