#include "EngineController.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaEnum>
#include <QTimer>
#include <QTcpSocket>
#include <QNetworkProxy>
#include <QSettings>
#include <QJsonArray>
#include <QSaveFile>
#include <QScopedValueRollback>
#include <QHostAddress>
#include <QRegularExpression>
#include <QNetworkInterface>
#include <QFutureWatcher>
#include <QPromise>
#include <QThreadPool>
#include <QUuid>
#include <algorithm>
#include "RustCoreEngine.h"
#include "RustCoreLibrary.h"
#include "RustDnsConfiguration.h"
#ifdef Q_OS_WIN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#endif
#include "../app/DpapiDataProtection.h"

namespace {
QByteArray networkIdentity(const QList<QNetworkInterface> &interfaces) {
    QStringList entries;
    for(const auto &iface:interfaces)if(iface.flags().testFlag(QNetworkInterface::IsUp)){
        entries.append(iface.name()+':'+QString::number(iface.flags().toInt()));
        for(const auto &address:iface.addressEntries())entries.append(iface.name()+':'+address.ip().toString()+':'+QString::number(address.prefixLength()));
    }
#ifdef Q_OS_WIN
    ULONG size=16384;QByteArray storage(size,0);
    auto result=GetAdaptersAddresses(AF_UNSPEC,GAA_FLAG_INCLUDE_GATEWAYS,nullptr,reinterpret_cast<IP_ADAPTER_ADDRESSES *>(storage.data()),&size);
    if(result==ERROR_BUFFER_OVERFLOW){storage.resize(size);result=GetAdaptersAddresses(AF_UNSPEC,GAA_FLAG_INCLUDE_GATEWAYS,nullptr,reinterpret_cast<IP_ADAPTER_ADDRESSES *>(storage.data()),&size);}
    if(result!=NO_ERROR)return {};
    for(auto *adapter=reinterpret_cast<IP_ADAPTER_ADDRESSES *>(storage.data());adapter;adapter=adapter->Next){
        if(adapter->OperStatus!=IfOperStatusUp)continue;
        const auto name=QString::fromLatin1(adapter->AdapterName);
        entries.append(name+':'+QString::fromLatin1(QByteArray(reinterpret_cast<const char *>(&adapter->NetworkGuid),sizeof(GUID)).toHex()));
        entries.append(name+':'+QString::number(adapter->Ipv4Metric)+':'+QString::number(adapter->Ipv6Metric));
        for(auto *dns=adapter->FirstDnsServerAddress;dns;dns=dns->Next)entries.append(name+":dns:"+QHostAddress(dns->Address.lpSockaddr).toString());
        for(auto *gateway=adapter->FirstGatewayAddress;gateway;gateway=gateway->Next)entries.append(name+":gateway:"+QHostAddress(gateway->Address.lpSockaddr).toString());
    }
    PMIB_IPFORWARD_TABLE2 routes=nullptr;
    if(GetIpForwardTable2(AF_UNSPEC,&routes)!=NO_ERROR)return {};
    for(ULONG index=0;index<routes->NumEntries;++index){const auto &route=routes->Table[index];
        if(route.DestinationPrefix.PrefixLength==0)entries.append(QString::number(route.InterfaceIndex)+":default:"+QString::number(route.Metric)+':'+QHostAddress(reinterpret_cast<const sockaddr *>(&route.NextHop)).toString());
    }
    FreeMibTable(routes);
#endif
    entries.sort();return QCryptographicHash::hash(entries.join('\n').toUtf8(),QCryptographicHash::Sha256);
}
QJsonObject legacyMatcher(const QString &type,const QString &pattern,bool resolve=true);
bool projectSubscriptionProfile(const QJsonObject &configuration,const QString &format,QVariantMap *projected,QString *error,bool *safeNodeFallback=nullptr,bool *hasSemantics=nullptr) {
    if(safeNodeFallback)*safeNodeFallback=false;
    if(hasSemantics)*hasSemantics=true;
    auto &library=RustCoreLibrary::instance();
    if(!library.load()||!library.importProfile()) {
        *error=QStringLiteral("Rust 完整配置接口不可用；请安装内核与应用匹配的完整版本。");return false;
    }
    auto bytes=QJsonDocument(QJsonObject{{"format",format},{"configuration",configuration}}).toJson(QJsonDocument::Compact);
    constexpr qsizetype Maximum=4*1024*1024;
    if(bytes.size()>Maximum){bytes.fill('\0');*error=QStringLiteral("完整配置超过 Rust 校验上限。");return false;}
    const auto call=library.importProfile();const auto *input=reinterpret_cast<const unsigned char *>(bytes.constData());
    const auto required=call(input,size_t(bytes.size()),nullptr,0);
    if(required<=0||required>Maximum){bytes.fill('\0');*error=QStringLiteral("Rust 完整配置校验返回无效长度。");return false;}
    QByteArray response(required,Qt::Uninitialized);
    const auto count=call(input,size_t(bytes.size()),reinterpret_cast<unsigned char *>(response.data()),size_t(response.size()));bytes.fill('\0');
    if(count!=required){response.fill('\0');*error=QStringLiteral("Rust 完整配置校验响应不完整。");return false;}
    QJsonParseError parseError;const auto document=QJsonDocument::fromJson(response,&parseError);response.fill('\0');
    if(parseError.error!=QJsonParseError::NoError||!document.isObject()||document.object().value("schema").toInt()!=1) {
        *error=QStringLiteral("Rust 完整配置校验响应无效。");return false;
    }
    const auto result=document.object();
    if(safeNodeFallback)*safeNodeFallback=result.value("safe_node_fallback")==QJsonValue(true);
    if(!result.value("ok").toBool()) {
        const auto code=result.value("error").toString(),field=result.value("field").toString();
        const auto safeCode=QRegularExpression("^[A-Za-z][A-Za-z0-9]{0,127}$").match(code).hasMatch()?code:QStringLiteral("ProfileInvalid");
        const auto safeField=QRegularExpression("^[A-Za-z][A-Za-z0-9_.\\[\\]-]{0,95}$").match(field).hasMatch()?field:QStringLiteral("configuration");
        *error=QStringLiteral("Rust 完整配置校验失败：%1（%2）；旧节点与网络配置保持不变。").arg(safeCode,safeField);return false;
    }
    if(!result.value("configuration").isObject()){*error=QStringLiteral("Rust 未返回完整配置投影。");return false;}
    if(hasSemantics)*hasSemantics=result.value("has_profile_semantics")!=QJsonValue(false);
    *projected=result.value("configuration").toObject().toVariantMap();return true;
}
QString profileMetadataNotice(const QJsonObject &metadata) {
    QStringList notices;
    if(metadata.value("managedConfig").isObject())notices.append(QStringLiteral("原配置的托管地址已保留，不会另行下载；更新使用本订阅在 Swirl 中保存的地址和周期。"));
    if(!metadata.value("preservedGeneral").toArray().isEmpty())notices.append(QStringLiteral("原客户端的界面、日志或连通性检测设置已保留，不会改写 Swirl 的对应设置。"));
    return notices.join(' ');
}
QJsonObject recordSubscriptionOutcome(QJsonObject snapshot,const QString &sourceId,const QString &format,const QString &mode,const QString &notice,const QJsonObject &metadata={},const QJsonObject &preservedConfiguration={}) {
    if(sourceId.isEmpty())return snapshot;
    if(snapshot.isEmpty())snapshot.insert("schema",1);
    auto outcomes=snapshot.value("subscriptionImportResults").toObject();
    auto outcome=QJsonObject{{"mode",mode},{"format",format},{"notice",notice},{"metadata",metadata}};
    // Incompatible/metadata-only profiles are inert private data. Preserve
    // them in the bounded encrypted catalog for diagnostics or future mapping;
    // never feed these retained bytes back into the active Core configuration.
    if(!preservedConfiguration.isEmpty())outcome.insert("preservedConfiguration",preservedConfiguration);
    outcomes.insert(sourceId,outcome);
    snapshot.insert("subscriptionImportResults",outcomes);return snapshot;
}
QJsonObject recordSubscriptionArchive(QJsonObject snapshot,const QString &sourceId,const NodeImporter::Result &result) {
    if(sourceId.isEmpty()||result.configuration.isEmpty())return snapshot;
    auto outcomes=snapshot.value("subscriptionImportResults").toObject(),outcome=outcomes.value(sourceId).toObject();
    outcome.insert("configurationFormat",result.configurationFormat);outcome.insert("sourceDigest",result.sourceDigest);
    outcomes.insert(sourceId,outcome);snapshot.insert("subscriptionImportResults",outcomes);return snapshot;
}
QString privateDigest(const QJsonObject &object) {
    auto bytes=QJsonDocument(object).toJson(QJsonDocument::Compact);
    const auto digest=QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());bytes.fill('\0');return digest;
}
QString subscriptionDefinitionDigest(const NodeSubscription &source) {
    return privateDigest({{"id",source.id},{"name",source.name},{"url",source.url.toString(QUrl::FullyEncoded)},
        {"format",source.formatHint},{"scope",source.importScope},{"downloadRoute",source.downloadRoute},{"interval",source.intervalMinutes},{"enabled",source.enabled}});
}
QList<ProxyNode> scopedNodes(QList<ProxyNode> nodes,const QJsonObject &network) {
    if(network.contains("activeSubscriptionId")) {
        const auto source=network.value("activeSubscriptionId").toString();
        nodes.removeIf([&](const auto &node){return node.sourceId!=source;});
    }
    return nodes;
}
QStringList routingRuleFields(const QString &rule) {
    auto fields=rule.split(',');
    for(auto &field:fields)field=field.trimmed();
    return fields;
}
int routingRuleTargetIndex(const QStringList &fields) {
    return fields.value(0)=="MATCH"?1:2;
}
bool destinationCidrRule(const QString &type) {
    return type=="IP-CIDR"||type=="IP-CIDR6";
}
QByteArray protectLanPassword(const QByteArray &input,bool decrypt) {
    return decrypt ? SwirlDpapi::unprotect(input) : SwirlDpapi::protect(input,L"Swirl LAN authentication");
}
}
EngineController::EngineController(std::unique_ptr<ProxyEngine> engine, QObject *parent, QString storePath,bool realAcceptance,std::unique_ptr<SystemProxySession::Backend> proxyBackend,bool controlledAcceptance)
    // Runtime acceptance counts explicit requests. Its own periodic probes
    // would add unrelated Rust connections and corrupt per-request deltas.
    : QObject(parent), m_engine(std::move(engine)), m_store(storePath),m_imports(&m_store,this),m_systemProxy(this,{},std::move(proxyBackend)),m_telemetry(storePath.isEmpty()?QString():storePath+".telemetry",storePath.isEmpty()&&!realAcceptance),m_controlledAcceptance(controlledAcceptance) {
    m_lanSession=std::make_unique<LanProxySession>(m_engine.get(),storePath.isEmpty()?QString():storePath+".lan-firewall/session.dpapi",this);
    connect(m_lanSession.get(),&LanProxySession::changed,this,[this]{m_networkError=m_lanSession->error();emit optionsChanged();emit statusChanged();});
    const auto retainedNodeConfiguration=[this](const QString &sourceId,bool nodesOnly) {
        auto retained=m_store.networkConfiguration();
        if(nodesOnly && !sourceId.isEmpty() && retained.contains("importedConfiguration") &&
           retained.value("importedConfiguration").toObject().value("sourceId").toString()==sourceId) {
            auto provenance=retained.value("importedConfiguration").toObject();
            provenance.insert("policyRetainedAfterNodesOnlyRefresh",true);
            retained.insert("importedConfiguration",provenance);
        }
        return retained;
    };
    m_imports.setAsyncConfigurationApplier([this,retainedNodeConfiguration](const NodeImporter::Result &result,const QString &sourceId,bool nodesOnly,
                                                  NodeImportService::ApplyCompletion completion,QString *error) {
        if(m_store.configurationV2()){
            if(!nodesOnly&&!m_imports.automaticImport()&&!result.configuration.isEmpty()){
                *error=QStringLiteral("完整配置需要本次独立确认；没有将来源配置直接应用为 V2 策略。");return false;
            }
            NodeStore::ImportPlan plan;if(!m_store.prepareImport(result.nodes,sourceId,&plan)){*error=m_store.error();return false;}
            auto retained=plan.retainedNetworkConfiguration();
            const auto notice=!result.configuration.isEmpty()?QStringLiteral("订阅仅更新节点；原配置的 DNS、规则、策略组、脚本、重写、MITM、监听与 TUN 均未启用，继续使用现有 Swirl 网络配置。原文仅加密保留，不会执行。"):QString();
            if(m_imports.automaticImport()){
                retained=recordSubscriptionOutcome(retained,sourceId,result.format,notice.isEmpty()?"nodes":"nodes-with-warning",notice,{},result.configuration);
                retained=recordSubscriptionArchive(retained,sourceId,result);
                m_imports.setImportOutcome(notice.isEmpty()?"nodes":"nodes-with-warning",notice);
            }
            return applyCatalogTransaction(plan,retained,std::move(completion),error);
        }
        if(result.format!="xray-v2ray-json" || !result.configuration.isEmpty()) {
            *error=QStringLiteral("此异步入口仅接受经过严格校验的 JSON 节点。");return false;
        }
        NodeStore::ImportPlan plan;
        if(!m_store.prepareImport(result.nodes,sourceId,&plan)){*error=m_store.error();return false;}
        const auto nodes=plan.nodes();QVariantMap canonical;
        if(!validateNetworkConfiguration(networkConfigurationSnapshot(),&canonical,&nodes)){*error=m_networkError;return false;}
        auto retained=retainedNodeConfiguration(sourceId,nodesOnly||m_imports.automaticImport());
        if(m_imports.automaticImport())retained=recordSubscriptionOutcome(retained,sourceId,result.format,"nodes",{});
        if(!m_store.commitImportAsync(plan,retained,std::move(completion))){*error=m_store.error();return false;}
        return true;
    });
    m_imports.setCatalogMutationApplier([this](const QString &operation,const QVariantMap &input,NodeImportService::ApplyCompletion completion,QString *error){
        NodeStore::ImportPlan plan;bool prepared=false;
        if(operation=="save_subscription")prepared=m_store.prepareSaveSubscription(input.value("id").toString(),input.value("name").toString(),input.value("url").toUrl(),
            input.value("interval").toInt(),input.value("enabled").toBool(),input.value("formatHint").toString(),QStringLiteral("nodes-only"),&plan,input.value("downloadRoute").toString());
        else if(operation=="remove_subscription")prepared=m_store.prepareRemoveSubscription(input.value("id").toString(),&plan);
        else if(operation=="clean_legacy")prepared=m_store.prepareCleanLegacyNodes(&plan);
        if(!prepared){*error=m_store.error();return false;}
        return applyCatalogTransaction(plan,plan.retainedNetworkConfiguration(),std::move(completion),error);
    });
    m_imports.setConfigurationApplier([this,retainedNodeConfiguration](const NodeImporter::Result &result,const QString &sourceId,bool nodesOnly,QString *error) {
        const auto &configuration=result.configuration;
        const bool automatic=m_imports.automaticImport();
        auto importNodes=[&](const QString &mode,const QString &notice,const QJsonObject &metadata=QJsonObject{}) {
            NodeStore::ImportPlan plan;
            if(!m_store.prepareImport(result.nodes,sourceId,&plan)){*error=m_store.error();return false;}
            const auto nodes=plan.nodes();QVariantMap canonical;
            if(!validateNetworkConfiguration(networkConfigurationSnapshot(),&canonical,&nodes)){*error=m_networkError;return false;}
            auto retained=retainedNodeConfiguration(sourceId,nodesOnly||automatic);
            if(automatic){retained=recordSubscriptionOutcome(retained,sourceId,result.format,mode,notice,metadata,result.configuration);retained=recordSubscriptionArchive(retained,sourceId,result);}
            if(!m_store.commitImport(plan,retained)){*error=m_store.error();return false;}
            if(automatic)m_imports.setImportOutcome(mode,notice);
            return true;
        };
        if(nodesOnly || automatic || result.configuration.isEmpty()) {
            const auto notice=automatic&&!result.configuration.isEmpty()?QStringLiteral("订阅仅更新节点；原配置的 DNS、规则、策略组、脚本、重写、MITM、监听与 TUN 均未启用，继续使用现有 Swirl 网络配置。原文仅加密保留，不会执行。"):QString();
            return importNodes(notice.isEmpty()?QStringLiteral("nodes"):QStringLiteral("nodes-with-warning"),notice);
        }
        if(result.configurationFormat!="clash"&&result.configurationFormat!="sing-box"&&(result.configurationFormat!="ini"||configuration.isEmpty())) {
            *error=QStringLiteral("此格式的完整配置尚未映射；未应用节点或全局配置，原有设置保持不变。");return false;
        }
        QVariantMap input;bool safeNodeFallback=false,hasSemantics=true;
        if(!projectSubscriptionProfile(configuration,result.configurationFormat,&input,error,&safeNodeFallback,&hasSemantics)) {
            if(!automatic||!safeNodeFallback)return false;
            const auto reason=QRegularExpression(QStringLiteral("\\bProfile[A-Za-z0-9]+\\b")).match(*error);
            const auto code=reason.hasMatch()?reason.captured():QStringLiteral("ProfileNotMapped");
            const auto notice=QStringLiteral("已自动提取有效节点；原配置的脚本、重写、MITM、全局设置、DNS、规则、策略组、监听与 TUN 均未启用，继续使用现有 Swirl 网络配置。原文仅加密保留，不会执行。（兼容性代码：%1）").arg(code);
            error->clear();return importNodes("nodes-with-warning",notice);
        }
        const auto metadata=QJsonObject::fromVariantMap(input.take("importMetadata").toMap());
        if(automatic&&!hasSemantics)return importNodes("nodes",profileMetadataNotice(metadata),metadata);
        if(!metadata.isEmpty())input.insert("importMetadata",metadata.toVariantMap());
        bool candidateValidationFailed=false;
        if(!importNodesAndConfiguration(result.nodes,sourceId,input,result.configuration,result.configurationFormat,&candidateValidationFailed)) {
            if(automatic&&safeNodeFallback&&candidateValidationFailed) {
                return importNodes("nodes-with-warning",QStringLiteral("ProfileNativeValidationUnsupported：本次 DNS、规则或策略参数无法由内核执行，未应用；有效节点已保留，继续使用现有 Swirl 网络配置。"));
            }
            *error=m_networkError;return false;
        }
        if(automatic)m_imports.setImportOutcome("full",profileMetadataNotice(metadata));
        return true;
    });
    m_imports.setConfigurationReviewHandlers([this](const QString &id){return reviewSubscriptionConfiguration(id);},
        [this](NodeImportService::ApplyCompletion completion,QString *error){return applyReviewedSubscriptionConfiguration(std::move(completion),error);},
        [this]{m_subscriptionReview.reset();});
    connect(m_engine.get(),&ProxyEngine::statusChanged,this,[this]{
        const QScopedValueRollback ingesting(m_ingestingEngineStatus,true);
        m_telemetry.ingest(m_engine->status());
    });
    connect(&m_telemetry,&TelemetryService::changed,this,[this]{if(!m_ingestingEngineStatus)emit statusChanged();});
    connect(&m_telemetry,&TelemetryService::nativeProbeRequested,this,[this](const QUrl &url,quint64 tag){if(!m_shuttingDown)m_engine->probeNodeTagged(url,tag);});
    connect(m_engine.get(),&ProxyEngine::probeRequestRejected,&m_telemetry,&TelemetryService::rejectNativeProbe);
    connect(&m_tests,&NodeTestService::changed,this,&EngineController::nodesChanged);
    connect(&m_tests,&NodeTestService::changed,this,[this]{
        if(!m_startAfterProbes||m_tests.busy()||m_probeStartPosted)return;
        m_probeStartPosted=true;const auto generation=m_probeStartGeneration;
        QTimer::singleShot(0,this,[this,generation]{
            if(m_shuttingDown||generation!=m_probeStartGeneration||!m_startAfterProbes)return;
            m_startAfterProbes=false;m_probeStartPosted=false;
            if(m_connectionRequested&&!processAlive()&&!m_tests.busy())startConfiguredSession();
            emit statusChanged();
        });
    });
    connect(&m_tests,&NodeTestService::diagnostic,this,[this](const QString &code,const QString &message){
        emit diagnostic(QStringLiteral("NodeTestService"),code,message);
    });
    connect(m_engine.get(),&ProxyEngine::diagnostic,this,&EngineController::diagnostic);
    connect(m_engine.get(),&ProxyEngine::tunRecoveryFinished,this,[this](bool success,const QString &message){
        if(!m_tunRecovering)return;
        m_tunRecovering=false;
        if(success&&!m_shuttingDown&&m_options.tunEnabled){
            if(beginTunTransition(false)&&m_tunTransition){m_tunTransition->recovery=true;emit statusChanged();return;}
            m_routingError=QStringLiteral("网络已恢复，但关闭 TUN 的设置未保存：")+m_routingError;
            emit statusChanged();emit tunRecoveryFinished(false,m_routingError);return;
        }
        m_routingError=success?QString():message;
        emit statusChanged();emit tunRecoveryFinished(success,message);
    });
    connect(m_engine.get(),&ProxyEngine::diagnostic,this,[this](const QString &module,const QString &code,const QString &message){
        if(module=="SwirlRust"&&(code=="SelectionUnsupported"||code=="SelectionFailed"))rollbackPendingSelection(message);
        if(module=="SwirlRust"&&(code=="RoutingUnsupported"||code=="RoutingFailed")){
            m_routingError=message;const auto actual=m_engine->status().mode;
            if(!actual.isEmpty()&&actual!=m_options.routingMode){m_options.routingMode=actual;m_options.directSession=actual=="direct";QSettings().setValue("Proxy/routingMode",actual);}
            emit statusChanged();
        }
    });
    connect(this,&EngineController::diagnostic,&m_diagnostics,[this](const QString &module,const QString &code,const QString &message){m_diagnostics.noteEvent(module+" / "+code,message);});
    // The encrypted node snapshot is authoritative after the first migration.
    // Read legacy settings only when no embedded network snapshot exists.
    auto configuration=m_store.networkConfiguration();
    QFile networkFile(m_store.filePath()+".network.json");
    if(configuration.isEmpty() && networkFile.open(QIODevice::ReadOnly)&&networkFile.size()<=1024*1024)
        configuration=QJsonDocument::fromJson(networkFile.readAll()).object();
    if(!configuration.isEmpty()) {
        if(configuration.value("schema").toInt()==1) {
            if(configuration.contains("proxyPort")) {
                const auto port=configuration.value("proxyPort");
                if(port.isDouble()&&port.toDouble()==port.toInt()&&port.toInt()>0&&port.toInt()<=65535)m_options.proxyPort=quint16(port.toInt());
                else m_networkError=QStringLiteral("保存的监听端口无效；连接仍须通过完整配置校验。");
            }
            m_options.tunEnabled=configuration.value("tun").toBool(false);
            m_options.meteredNetwork=configuration.value("metered").toBool(false);
            m_options.meteredAllowlist=configuration.value("meteredAllowlist").toVariant().toStringList();
            m_tunBeforeMetered=configuration.value("tunBeforeMetered").toBool(false);
            m_modeBeforeMetered=configuration.value("modeBeforeMetered").toString("rule");
            m_options.lanUsername=configuration.value("lanUsername").toString();
            m_options.lanPassword=QString::fromUtf8(protectLanPassword(QByteArray::fromBase64(configuration.value("lanPasswordProtected").toString().toLatin1()),true));
            // LAN exposure always needs a fresh explicit user action and current
            // interface/profile/firewall validation. A saved switch is not authority.
            m_options.allowLan=false;
            m_options.lanConfiguration=configuration.value("lanConfiguration").toObject().toVariantMap();
            m_options.dnsConfig=configuration.value("dns").toObject().toVariantMap();
            for(const auto &rule:configuration.value("rules").toArray())m_options.customRules.append(rule.toString());
            m_options.customGroups=configuration.value("groups").toArray().toVariantList();
        } else m_networkError=QStringLiteral("网络配置文件格式无效，未加载。");
    }
    m_nativeDocumentRouting=configuration.value("nativeDocumentRouting").toBool(false);
    m_smartRoutingEligible=storePath.isEmpty()||realAcceptance;
    updateRoutingFlags();
    connect(&m_systemProxy,&SystemProxySession::changed,this,[this] {
        if(!m_systemProxy.owned()&&!m_systemProxy.error().isEmpty())m_proxyRequested=false;
        const auto state=m_systemProxy.owned()?(m_systemProxy.enabled()?QStringLiteral("Swirl 已接管 Windows 系统代理"):QStringLiteral("接管状态未确认，恢复快照已保留")):QStringLiteral("Swirl 未接管 Windows 系统代理");
        if(state!=m_previousProxyState){m_previousProxyState=state;m_diagnostics.noteEvent(QStringLiteral("Windows 系统代理"),state);}
        emit statusChanged();
    });
    connect(&m_systemProxy,&SystemProxySession::enableFinished,this,[this](quint64 request,bool success) {
        if(request!=m_proxyEnableRequest)return;
        m_proxyEnableRequest=0;m_proxyChecking=false;
        if(m_shuttingDown)return;
        if(!success){failSystemProxyRequest(m_systemProxy.error().isEmpty()?QStringLiteral("系统代理接管失败，已停止本次开启。"):m_systemProxy.error());return;}
        emit statusChanged();
    });
    connect(&m_systemProxy,&SystemProxySession::releaseFinished,this,[this](bool success) {
        if(m_tunTransition){QTimer::singleShot(0,this,&EngineController::advanceTunTransition);return;}
        if(m_shuttingDown) {
            // All release observers must see the live listener before stop.
            // A failed/timed-out attempt also completes this bounded wait;
            // SystemProxySession retains its recovery journal and guard.
            QTimer::singleShot(0,this,[this]{finishShutdownAfterProxyRelease();});
            return;
        }
        if(m_stopPhase==StopPhase::ReleasingProxy) {
            // Keep the listener alive through every release observer. The
            // queued continuation also rechecks policy and shutdown ownership.
            QTimer::singleShot(0,this,[this]{finishStopAfterProxyRelease();});
            return;
        }
        if(!success)return;
        // A new listener may have become ready while a guard held the restore
        // lock. Resume the still-current intent without requiring another core
        // telemetry event, and re-check cancellation at queued dispatch time.
        QTimer::singleShot(0,this,[this]{
            if(!m_shuttingDown&&m_proxyRequested&&!m_systemProxy.owned()&&!m_systemProxy.busy()&&!m_proxyChecking)setSystemProxy(true);
        });
    });
    QSettings settings;
    // Retired engine preferences remain on disk for data preservation, but
    // never influence this Rust-only runtime or prevent its startup.
    m_options.routingMode=settings.value("Proxy/routingMode","rule").toString();
    if(m_options.routingMode!="rule"&&m_options.routingMode!="global"&&m_options.routingMode!="direct")m_options.routingMode="rule";
    if(m_options.meteredNetwork)m_options.routingMode="rule";
    connect(m_engine.get(),&ProxyEngine::statusChanged,this,[this] {
        const auto s=m_engine->status();
        if(m_tunTransition)QTimer::singleShot(0,this,&EngineController::advanceTunTransition);
        if(!m_pendingSelection.isEmpty()) {
            if(s.processAlive&&s.apiHealthy&&s.selectedNodeId==m_pendingSelection) {
                m_options.selectedNodeId=m_pendingSelection;m_options.directSession=false;
                m_pendingSelection.clear();m_previousSelection.clear();emit selectionChanged();
            }else if(s.state==ProxyEngine::State::Failed)rollbackPendingSelection(QStringLiteral("节点切换未完成，保留原选择。"));
        }
        if(m_meteredPending && s.state==ProxyEngine::State::Running && s.tunEnabled)m_meteredPending=false;
        if(m_meteredPending && s.state==ProxyEngine::State::Failed){
            m_meteredPending=false;m_options.meteredNetwork=false;
            m_options.tunEnabled=m_meteredOldTun;m_options.routingMode=m_meteredOldMode;
            m_routingError=QStringLiteral("计费模式未生效：")+s.message;saveNetworkConfiguration();
        }
        m_diagnostics.setProxyPort(s.processAlive?s.proxyPort:0);
        if(s.state!=m_previousEngineState){
            if(s.state==ProxyEngine::State::Degraded)m_diagnostics.noteEvent(QStringLiteral("控制接口异常"),QStringLiteral("控制接口采样暂时失败；保留现有数据隧道与系统代理。"));
            else if(s.state==ProxyEngine::State::Failed)m_diagnostics.noteEvent(QStringLiteral("Swirl 引擎异常"),s.message);
            m_previousEngineState=s.state;
        }
        m_imports.setDownloadProxy(s.processAlive&&(s.state==ProxyEngine::State::Running||s.state==ProxyEngine::State::Degraded)?s.proxyPort:0);
        if(m_store.configurationV2()&&!m_policyBusy) {
            const auto saved=m_store.configurationReceipt();auto receipt=s.configurationReceipt;
            if(s.processAlive&&s.apiHealthy&&receipt.value("applied_revision")==saved.value("saved_revision")&&
               receipt.value("plan_digest")==saved.value("plan_digest")&&receipt.value("transaction_state").toString("idle")=="idle") {
                receipt.insert("scope","new-requests-applied");
                if(receipt!=m_policyReceipt){m_policyReceipt=receipt;emit policyChanged();}
            } else if(!s.processAlive) {
                auto offline=saved;offline.insert("scope","saved-next-connect");
                if(offline!=m_policyReceipt){m_policyReceipt=offline;emit policyChanged();}
            }
        }
        if(s.state==ProxyEngine::State::Stopping||s.state==ProxyEngine::State::Stopped||s.state==ProxyEngine::State::Failed) {
            cancelSystemProxyCheck();
            // Shutdown already owns the restore attempt. In particular, stop
            // after its timeout must not start another asynchronous release.
            if(!m_shuttingDown)m_systemProxy.disable();
            if(s.state==ProxyEngine::State::Failed){
                if(m_proxyRequested&&m_routingError.isEmpty()&&!s.message.isEmpty())m_routingError=s.message;
                m_proxyRequested=false;
            }
        } else if(s.state==ProxyEngine::State::Running&&s.apiHealthy&&m_proxyRequested&&!m_systemProxy.owned()&&!m_proxyChecking)setSystemProxy(true);
    });
    if(m_options.tunEnabled&&!tunSupported())m_routingError=QStringLiteral("TUN 启动组件或驱动缺失，请重新安装完整测试包，或先关闭已保存的增强模式。");
    connect(m_engine.get(), &ProxyEngine::statusChanged, this, &EngineController::statusChanged);
    connect(m_engine.get(),&ProxyEngine::configurationCommandFinished,this,&EngineController::policyCommandCompleted);
    m_options.nodes=availableNodes();
    connect(&m_store,&NodeStore::changed,this,[this]{
        const auto nodes=m_store.nodes();QSet<QString> present,removed,removedNames;
        for(const auto &node:nodes)present.insert(node.id);
        for(const auto &node:m_options.nodes)if(!present.contains(node.id)){removed.insert(node.id);removedNames.insert(node.name);}
        const auto status=m_engine->status();
        bool invalidated=removed.contains(status.selectedNodeId)||removed.contains(m_options.selectedNodeId)||
            (!status.selectedNodeId.isEmpty()&&!present.contains(status.selectedNodeId))||
            (!m_pendingSelection.isEmpty()&&!present.contains(m_pendingSelection));
        for(const auto &entry:m_options.customGroups)for(const auto &member:entry.toMap().value("proxies").toStringList())
            invalidated=invalidated||removed.contains(member);
        for(const auto &node:m_options.nodes)invalidated=invalidated||removedNames.contains(node.parameters.value("dialer-proxy").toString());
        for(const auto &rule:m_options.customRules){const auto fields=routingRuleFields(rule);invalidated=invalidated||removed.contains(fields.value(routingRuleTargetIndex(fields)));}
        if(invalidated&&!m_store.configurationV2()&&(m_connectionRequested||status.processAlive||busy())) {
            // Revocation closes the Rust snapshot before it can continue using
            // deleted credentials. Do not roll back a pending choice to a node
            // that has just been removed, or automatically pick another exit.
            m_pendingSelection.clear();m_previousSelection.clear();
            // Revocation is a security stop, not a retryable user disconnect:
            // an owned proxy must not extend the lifetime of deleted secrets.
            m_proxyRequested=false;m_connectionRequested=false;m_restartPending=false;
            m_stopPhase=StopPhase::StoppingCore;m_routingError.clear();cancelSystemProxyCheck();m_systemProxy.disable();
            m_options.selectedNodeId.clear();m_options.directSession=false;m_engine->stop();m_stopPhase=StopPhase::Idle;
            m_nodeError=QStringLiteral("正在使用的节点或策略依赖已删除；相应连接已停止，请重新选择节点。");
            emit diagnostic("EngineController","NodeSourceRevoked",m_nodeError);
        }
        if(!m_connectionRequested) {
            m_options.nodes=availableNodes();m_options.selectedNodeId=m_store.selectedId();
            const auto configuration=m_store.networkConfiguration();
            if(!removed.isEmpty()&&configuration.value("schema").toInt()==1) {
                m_options.customRules.clear();for(const auto &rule:configuration.value("rules").toArray())m_options.customRules.append(rule.toString());
                m_options.customGroups=configuration.value("groups").toArray().toVariantList();
                m_nativeDocumentRouting=configuration.value("nativeDocumentRouting").toBool(false);updateRoutingFlags();
            }
            emit optionsChanged();
        }
        m_tests.invalidateResults();emit nodesChanged();emit nodeCatalogChanged();
    });
    connect(&m_store,&NodeStore::selectionChanged,this,&EngineController::selectionChanged);
    connect(this,&EngineController::nodesChanged,this,&EngineController::selectionChanged);
    connect(&m_imports,&NodeImportService::changed,this,&EngineController::statusChanged);
    connect(&m_imports,&NodeImportService::nodesApplied,this,[this]{
        // A background subscription refresh must not interrupt live Codex/WS
        // streams. The current immutable engine snapshot lives until reconnect.
        if(!m_store.configurationV2()&&m_connectionRequested && (processAlive() || busy())) {
            const auto active=m_engine->status().selectedNodeId;bool retained=false;
            for(const auto &node:m_store.nodes())if(node.id==active){retained=true;break;}
            if(retained) {
                m_nodeError=QStringLiteral("节点库已更新；当前连接继续使用启动时配置。新增节点与凭据更新在手动断开重连后生效。");
                emit diagnostic("EngineController","SubscriptionUpdateDeferred",m_nodeError);
            }
        }
        emit nodesChanged();
    });
    const auto nodePresentation=[this] {
        const auto nodeStatus=m_engine->status();
        // Rust node rows show the dedicated NodeTestService measurement, never
        // the current session's full request latency or byte counters.
        return QVariantList{int(nodeStatus.state),nodeStatus.selectedNodeId,int(nodeStatus.nodeHealth),int(nodeStatus.requestState),nodeStatus.processAlive,nodeStatus.apiHealthy,nodeStatus.directSession,nodeStatus.nodeBusy,m_connectionRequested,m_options.selectedNodeId};
    };
    m_previousNodePresentation=nodePresentation();
    connect(m_engine.get(),&ProxyEngine::statusChanged,this,[this,nodePresentation] {
        const auto presentation=nodePresentation();
        if(presentation!=m_previousNodePresentation){m_previousNodePresentation=presentation;emit nodesChanged();}
        if (!m_shuttingDown && m_restartPending && m_engine->status().state==ProxyEngine::State::Stopped) {
            m_restartPending=false;
            QTimer::singleShot(0,this,[this]{if(!m_shuttingDown && m_connectionRequested && (!m_options.selectedNodeId.isEmpty()||m_options.directSession))m_engine->start(m_options);});
        }
    });
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this,[this]{shutdown();});
    initializePolicyConfiguration();
    QTimer::singleShot(0,this,[this]{
        if(!m_shuttingDown)m_engine->lanCommand({{"op","lan_capabilities"},{"request_id",QUuid::createUuid().toString(QUuid::WithoutBraces)}});
    });
    auto *interfaces=new QTimer(this);interfaces->setInterval(15000);
    connect(interfaces,&QTimer::timeout,this,&EngineController::refreshLanAddresses);interfaces->start();
    QTimer::singleShot(0,this,&EngineController::refreshLanAddresses);
}
void EngineController::updateRoutingFlags() {
    m_options.smartRouting=m_smartRoutingEligible&&!m_nativeDocumentRouting&&m_options.customRules.isEmpty();
    m_options.nativePrivateRouting=m_smartRoutingEligible&&!m_nativeDocumentRouting&&!m_options.customRules.isEmpty();
}
QString EngineController::engineIdentityLabel() const {
    const auto status=m_engine->status();
    QString identity;
    if(status.processAlive) {
        identity=status.engineKind==QStringLiteral("rust")?QStringLiteral("Swirl"):QStringLiteral("未知内核");
    } else identity=QStringLiteral("Swirl");
    const auto version=QCoreApplication::applicationVersion();
    return version.isEmpty()?identity:identity+QStringLiteral(" · v")+version;
}
bool EngineController::prepareRealAcceptance() {
    if(processAlive()||busy())return false;
    // Test-only caller: select a supported route before starting the engine.
    // Do not write QSettings, touch the system proxy, or inherit a saved TUN.
    m_options.routingMode="global";
    m_options.smartRouting=false;
    m_options.nativePrivateRouting=false;
    m_options.tunEnabled=false;
    m_options.meteredNetwork=false;
    m_options.allowLan=false;
    emit statusChanged();
    return true;
}
QString EngineController::stateText() const {
    switch (m_engine->status().state) {
    case ProxyEngine::State::Stopped: return QStringLiteral("已停止");
    case ProxyEngine::State::Validating: return QStringLiteral("正在校验");
    case ProxyEngine::State::Starting: return QStringLiteral("正在启动 Rust Core");
    case ProxyEngine::State::Running: return QStringLiteral("Rust Core 运行中");
    case ProxyEngine::State::Degraded: return QStringLiteral("Rust Core 状态异常");
    case ProxyEngine::State::Stopping: return QStringLiteral("正在停止");
    case ProxyEngine::State::Failed: return QStringLiteral("引擎异常");
    }
    return {};
}
QString EngineController::errorCode() const {
    return QString::fromLatin1(QMetaEnum::fromType<ProxyEngine::Error>().valueToKey(int(m_engine->status().error)));
}
bool EngineController::busy() const {
    const auto state = m_engine->status().state;
    return m_tunTransition.has_value()||m_tunRecovering||m_startAfterProbes||m_stopPhase==StopPhase::ReleasingProxy||m_stopPhase==StopPhase::StoppingCore
        ||(m_stopAfterPolicy&&m_stopPhase!=StopPhase::ReleaseFailed)
        ||state == ProxyEngine::State::Validating || state == ProxyEngine::State::Starting || state == ProxyEngine::State::Stopping;
}
void EngineController::start() { if(canStart())startConfiguredSession(); }
void EngineController::stop() {
    if(m_shuttingDown||m_stopPhase==StopPhase::StoppingCore)return;
    if(m_tunTransition){
        m_tunTransition->cancelled=true;m_tunTransition->proxyIntent=false;m_connectionRequested=false;
        ++m_probeStartGeneration;m_startAfterProbes=false;m_probeStartPosted=false;
        if(m_tunTransition->phase==TunPhase::Starting){m_tunTransition->rollback=true;m_tunTransition->phase=TunPhase::StoppingCore;m_engine->stop();}
        QTimer::singleShot(0,this,&EngineController::advanceTunTransition);emit statusChanged();return;
    }
    ++m_probeStartGeneration;m_startAfterProbes=false;m_probeStartPosted=false;
    if(m_stopPhase==StopPhase::ReleasingProxy) {
        // changed/status observers can re-enter while disable() is still
        // emitting its release result. Never stop from inside that emission.
        QTimer::singleShot(0,this,[this]{finishStopAfterProxyRelease();});
        return;
    }
    if(m_stopPhase==StopPhase::ReleaseFailed)m_routingError.clear();
    m_stopPhase=StopPhase::ReleasingProxy;
    if(m_lanSession)m_lanSession->stop();
    m_proxyRequested=false;m_connectionRequested=false;m_restartPending=false;cancelSystemProxyCheck();m_systemProxy.disable();
    if(m_policyBusy){
        m_stopAfterPolicy=true;
        if(m_policyWaitingForStop)finishStopAfterProxyRelease();
        else if(m_policyState=="preparing"&&!m_policyIntentDurable&&!m_policyRestartRecovery)finishPolicyMutation(false,QStringLiteral("用户停止，候选尚未写入或激活。"));
        else if(m_policyState=="reconciling"&&!m_policyDiskWrite)recoverPolicyConfiguration();
        finishStopAfterProxyRelease();
        emit statusChanged();return;
    }
    finishStopAfterProxyRelease();
}
void EngineController::finishStopAfterProxyRelease() {
    if(m_shuttingDown||m_stopPhase!=StopPhase::ReleasingProxy||m_systemProxy.busy())return;
    if(m_systemProxy.owned()) {
        // The owner process stays alive after a normal stop request. Its guard
        // cannot recover a dead in-process listener while that owner still runs.
        // Keep serving the owned endpoint, preserve recovery evidence, and let
        // the same stop control retry without reacquiring or restarting Core.
        m_stopPhase=StopPhase::ReleaseFailed;
        m_routingError=(processAlive()
            ?QStringLiteral("系统代理尚未恢复，内核保持运行；请重试关闭代理。")
            :QStringLiteral("系统代理尚未恢复，内核已停止；请重试恢复系统设置。"))+m_systemProxy.error();
        emit statusChanged();return;
    }
    // A durable policy transaction may need the Core stopped to reconcile its
    // receipt. That explicit waiting state is safe to advance; other phases
    // retain their existing completion/admission gates.
    if(m_policyBusy&&!m_policyWaitingForStop)return;
    m_stopPhase=StopPhase::StoppingCore;
    rollbackPendingSelection(QStringLiteral("节点切换已取消，保留原选择。"));
    if(m_shuttingDown)return;
    m_diagnostics.noteEvent(QStringLiteral("Swirl 操作"),QStringLiteral("用户停止引擎，现有本机代理连接将关闭。"));
    m_options.selectedNodeId.clear();m_options.directSession=false;
    const auto state=m_engine->status().state;
    if(state!=ProxyEngine::State::Stopped&&state!=ProxyEngine::State::Stopping)m_engine->stop();
    m_stopPhase=StopPhase::Idle;
    emit statusChanged();
}
void EngineController::shutdown() {
    if(m_shuttingDown)return;
    m_tunTransition.reset();
    rollbackPendingSelection(QStringLiteral("节点切换已取消，保留原选择。"));
    m_shuttingDown=true;m_stopPhase=StopPhase::Idle;m_connectionRequested=false;m_restartPending=false;
    ++m_probeStartGeneration;m_startAfterProbes=false;m_probeStartPosted=false;m_proxyRequested=false;
    cancelSystemProxyCheck();
    if(m_lanSession)m_lanSession->stop();
    m_imports.shutdown();m_tests.cancel();
    m_shutdownAwaitingProxyRelease=true;
    m_systemProxy.disable();
    if(!m_systemProxy.busy())finishShutdownAfterProxyRelease();
}
void EngineController::finishShutdownAfterProxyRelease() {
    if(!m_shuttingDown||!m_shutdownAwaitingProxyRelease||m_systemProxy.busy())return;
    m_shutdownAwaitingProxyRelease=false;
    m_engine->stop();
}
void EngineController::refresh() { m_engine->refresh(); }

QVariantList EngineController::nodes() const {
    auto rows=nodeCatalog(); const auto status=m_engine->status();
    for (auto &value : rows) {
        auto row=value.toMap(); const bool active=processAlive() && row.value("id").toString()==status.selectedNodeId;
        row.insert("address",row.value("host").toString().isEmpty()?QStringLiteral("协议扩展配置"):row.value("host").toString()+":"+row.value("port").toString());
        const auto id=row.value("id").toString();
        row.insert("nodeReference",NodeTestService::nodeReference(id));
        row.insert("connectionState",nodeConnectionState(id));
        row.insert("networkVerified",active&&m_connectionRequested&&m_options.selectedNodeId==id&&status.requestState==ProxyEngine::RequestState::Succeeded&&status.nodeHealth!=ProxyEngine::NodeHealth::Unavailable&&status.state!=ProxyEngine::State::Failed);
        const auto measured=m_tests.result(id);
        QString nodeStatus=QStringLiteral("未测试");
        if(m_tests.testing(id))nodeStatus=QStringLiteral("测试中");
        else if(!measured.isEmpty())nodeStatus=measured.value("success").toBool()?QStringLiteral("可用"):
            measured.value("error").toString().contains("timeout",Qt::CaseInsensitive)||measured.value("error").toString().contains(QStringLiteral("超时"))?QStringLiteral("超时"):QStringLiteral("测试失败");
        const auto connection=row.value("connectionState").toString();
        if(connection!=QStringLiteral("未连接"))nodeStatus=connection;
        row.insert("status",nodeStatus);
        // Keep the stable status families used by filters, while the table
        // explains the observed failure stage. Active connection state wins.
        row.insert("statusDetail",connection==QStringLiteral("未连接")&&!m_tests.testing(id)&&!measured.isEmpty()&&!measured.value("success").toBool()
            ?NodeTestService::failureStatusText(measured):nodeStatus);
        row.insert("testAvailable",!m_tests.testing(id)&&measured.value("success").toBool());
        row.insert("testPending",m_tests.testing(id));
        row.insert("exitLatency",!m_tests.testing(id)&&measured.value("success").toBool()?measured.value("latency").toLongLong():qint64(-1));
        row.insert("probeStatusText",m_tests.testing(id)?QStringLiteral("检测中"):measured.isEmpty()?QStringLiteral("—"):
            measured.value("success").toBool()?QString::number(measured.value("latency").toLongLong())+QStringLiteral(" ms"):NodeTestService::failureStatusText(measured));
        // Never substitute a connection-state RTT for an HTTP node-probe measurement.
        row.insert("latency",QStringLiteral("—"));
        if(!measured.isEmpty()){
            const auto timing=measured.value("latency");
            bool valid=false;const auto elapsed=timing.toLongLong(&valid);
            row.insert("latency",measured.value("success").toBool()&&valid&&elapsed>=0?QString::number(elapsed):QStringLiteral("失败"));
            row.insert("testHttp",measured.value("http"));row.insert("testError",measured.value("error"));
        }
        value=row;
    }
    return rows;
}
QList<ProxyNode> EngineController::availableNodes() const {
    return scopedNodes(m_store.nodes(),m_store.networkConfiguration());
}
QVariantList EngineController::nodeCatalog() const {
    auto rows=m_store.publicRows();
    if(subscriptionScopeEnabled()) {
        const auto source=activeSubscriptionId();
        rows.removeIf([&](const auto &row){return row.toMap().value("sourceId").toString()!=source;});
    }
    return rows;
}
bool EngineController::selectSubscription(const QString &id) {
    if(subscriptionScopeEnabled()&&activeSubscriptionId()==id)return true;
    if(!m_store.configurationV2()&&!m_policyMigrationError.isEmpty()){m_policyError=m_policyMigrationError;emit policyChanged();return false;}
    NodeStore::ImportPlan plan;
    if(!m_store.prepareSelectSubscription(id,&plan)){m_policyError=m_store.error();emit policyChanged();return false;}
    auto network=plan.retainedNetworkConfiguration();
    if(!m_store.configurationV2()){
        auto initial=serializedNetworkConfiguration();
        if(initial.isEmpty()){m_policyError=m_networkError;emit policyChanged();return false;}
        for(auto it=network.constBegin();it!=network.constEnd();++it)initial.insert(it.key(),it.value());
        network=initial;
    }
    QSet<QString> allowed;
    for(const auto &node:scopedNodes(plan.nodes(),network))allowed.insert(node.id);
    auto snapshots=network.value("subscriptionPolicySnapshots").toObject();
    if(!snapshots.contains("base"))snapshots.insert("base",m_policyDocument);
    auto sourcePolicies=snapshots.value("sources").toObject();
    const auto sources=m_store.subscriptions();
    if(subscriptionScopeEnabled()&&(activeSubscriptionId().isEmpty()||std::any_of(sources.cbegin(),sources.cend(),
        [this](const auto &source){return source.id==activeSubscriptionId();})))sourcePolicies.insert(activeSubscriptionId(),m_policyDocument);
    const auto original=sourcePolicies.contains(id)?sourcePolicies.value(id).toObject():snapshots.value("base").toObject();
    snapshots.insert("sources",sourcePolicies);network.insert("subscriptionPolicySnapshots",snapshots);
    QSet<QString> groups;for(const auto &entry:original.value("groups").toArray())groups.insert(entry.toObject().value("id").toString());
    const std::function<QJsonValue(const QJsonValue &)> restrictTarget=[&](const QJsonValue &value)->QJsonValue {
        if(value.isArray()){QJsonArray result;for(const auto &entry:value.toArray())result.append(restrictTarget(entry));return result;}
        if(!value.isObject())return value;
        auto object=value.toObject();
        if(object.value("kind")==QJsonValue("node")&&!allowed.contains(object.value("id").toString()))return QJsonObject{{"kind","reject"}};
        if(object.value("kind")==QJsonValue("group")&&!groups.contains(object.value("id").toString()))return QJsonObject{{"kind","reject"}};
        if(object.contains("members")) {
            QJsonArray members;
            for(const auto &entry:object.value("members").toArray()) {
                const auto target=entry.toObject();
                if(target.value("kind")!=QJsonValue("node")||allowed.contains(target.value("id").toString()))members.append(entry);
            }
            object.insert("members",members);
            if(object.contains("selected")&&!members.contains(object.value("selected")))object.remove("selected");
        }
        for(auto it=object.begin();it!=object.end();++it)if(it.key()!="missing_targets")it.value()=restrictTarget(it.value());
        return object;
    };
    auto document=restrictTarget(original).toObject();QSet<QString> changedGroups;
    const auto originalGroups=original.value("groups").toArray(),restrictedGroups=document.value("groups").toArray();
    for(qsizetype index=0;index<originalGroups.size();++index)if(originalGroups[index]!=restrictedGroups[index])changedGroups.insert(originalGroups[index].toObject().value("id").toString());
    for(qsizetype pass=0;pass<restrictedGroups.size();++pass){const auto count=changedGroups.size();
        for(const auto &entry:restrictedGroups){const auto group=entry.toObject();
            for(const auto &member:group.value("members").toArray())if(member.toObject().value("kind")==QJsonValue("group")&&changedGroups.contains(member.toObject().value("id").toString()))changedGroups.insert(group.value("id").toString());
        }
        if(changedGroups.size()==count)break;
    }
    const auto previousDefault=original.value("default_policy").toObject().value("target").toObject();
    if((previousDefault.value("kind")==QJsonValue("group")&&(!groups.contains(previousDefault.value("id").toString())||changedGroups.contains(previousDefault.value("id").toString())))||
       (previousDefault.value("kind")==QJsonValue("node")&&!allowed.contains(previousDefault.value("id").toString()))){
        auto policy=document.value("default_policy").toObject();policy.insert("target",QJsonObject{{"kind","unconfigured"}});document.insert("default_policy",policy);
    }
    document.insert("missing_targets",QJsonArray{});
    network.insert("policyDocumentV2",document);
    // Choosing a source is sufficient intent to adopt the losslessly converted
    // policy. Validate and commit the source and policy in the same transaction.
    if(!m_store.configurationV2())m_policyMigrationConfirmed=true;
    const bool accepted=applyCatalogTransaction(plan,network,[this](bool ok,const QString &error){
        m_nodeError=ok?QString():error;emit nodesChanged();emit nodeCatalogChanged();emit optionsChanged();
    },&m_policyError);
    if(accepted)m_tests.cancel();
    else m_policyMigrationConfirmed=false;
    return accepted;
}
QVariantList EngineController::nodeDiagnosticRows() const {
    QVariantList result;
    for(const auto &value:nodes()) {
        const auto row=value.toMap();const auto measured=m_tests.result(row.value("id").toString());
        // A stable opaque reference links the visible node, its result and log.
        // Never export names, endpoints, IDs, credentials or source parameters.
        result.append(QVariantMap{{"nodeReference",row.value("nodeReference")},{"protocol",row.value("protocol")},
            {"imported",true},{"executable",row.value("nativeExecutable")},{"connectionState",row.value("connectionState")},
            {"requestVerified",row.value("networkVerified")},{"tested",!measured.isEmpty()},
            {"testSucceeded",measured.value("success",false)},{"phase",measured.value("phase")},
            {"failureCode",measured.value("failureCode")},{"httpStatus",measured.value("http")},
            {"outboundConnectMs",measured.value("outboundConnectMs",-1)},{"originTlsMs",measured.value("originTlsMs",-1)},
            {"testedAt",measured.value("time")}});
    }
    return result;
}
QString EngineController::nodeConnectionState(const QString &id) const {
    if(id.isEmpty()||!m_connectionRequested||m_options.selectedNodeId!=id)return QStringLiteral("未连接");
    const auto status=m_engine->status();const bool active=processAlive()&&status.selectedNodeId==id;
    if(status.state==ProxyEngine::State::Failed||status.requestState==ProxyEngine::RequestState::Failed||status.nodeHealth==ProxyEngine::NodeHealth::Unavailable)return QStringLiteral("连接失败");
    if(active&&status.requestState==ProxyEngine::RequestState::Succeeded)return QStringLiteral("已连接");
    if(busy()||status.nodeBusy)return QStringLiteral("正在连接");
    return active?QStringLiteral("会话就绪 · 未验证"):QStringLiteral("未连接");
}
QString EngineController::selectedNodeName() const {
    for (const auto &n:m_store.nodes()) if(n.id==m_store.selectedId())return n.name;
    return QStringLiteral("未选择节点");
}
QString EngineController::nodeStateText() const {
    if (connected()&&m_engine->status().directSession)return QStringLiteral("直接连接");
    return nodeConnectionState(activeNodeId());
}
QString EngineController::requestStateText() const {
    const auto s=m_engine->status();
    if(!s.nodeMessage.isEmpty())return s.nodeMessage;
    switch(s.requestState) {
    case ProxyEngine::RequestState::NotTested:return QStringLiteral("尚未发起实际请求");
    case ProxyEngine::RequestState::InProgress:return QStringLiteral("正在通过本机代理请求");
    case ProxyEngine::RequestState::Succeeded:return QStringLiteral("实际请求成功");
    case ProxyEngine::RequestState::Failed:return QStringLiteral("实际请求失败");
    }
    return {};
}
void EngineController::setProxyPort(int port) {
    if(!canStart()||port<1||port>65535||port==m_options.proxyPort)return;
    if(m_store.configurationV2()) {
        auto candidate=m_options;candidate.proxyPort=quint16(port);
        applyPolicyConfiguration(m_policyDocument,candidate);return;
    }
    m_options.proxyPort=quint16(port);emit optionsChanged();
}
bool EngineController::saveNode(const QVariantMap &input) {
    if(m_store.configurationV2()){
        NodeStore::ImportPlan plan;if(!m_store.prepareSaveNode(input,&plan)){m_nodeError=m_store.error();emit nodesChanged();return false;}
        return applyCatalogTransaction(plan,plan.retainedNetworkConfiguration(),[this](bool ok,const QString &error){m_nodeError=ok?QString():error;emit nodesChanged();},&m_nodeError);
    }
    if(processAlive() || busy() || m_imports.busy()) { m_nodeError=QStringLiteral("请先断开引擎并等待导入完成，再编辑节点。");emit nodesChanged();return false; }
    m_nodeError.clear(); const bool ok=m_store.saveNode(input);emit nodesChanged();return ok;
}
bool EngineController::deleteNode(const QString &id) {
    if(m_store.configurationV2()){
        NodeStore::ImportPlan plan;if(!m_store.prepareRemoveNode(id,&plan)){m_nodeError=m_store.error();emit nodesChanged();return false;}
        return applyCatalogTransaction(plan,plan.retainedNetworkConfiguration(),[this](bool ok,const QString &error){m_nodeError=ok?QString():error;emit nodesChanged();},&m_nodeError);
    }
    if(processAlive() || busy() || m_imports.busy()){m_nodeError=QStringLiteral("请先断开引擎并等待导入完成，再删除节点。");emit nodesChanged();return false;}
    m_nodeError.clear();const bool ok=m_store.removeNode(id);emit nodesChanged();return ok;
}
bool EngineController::chooseNode(const QString &id) {
    if(m_shuttingDown)return false;
    if(m_store.configurationV2()){
        if(id.isEmpty()){m_policyError=QStringLiteral("默认策略不能通过空选择隐式直连。");emit policyChanged();return false;}
        auto document=m_policyDocument;auto entity=document.value("default_policy").toObject();
        entity.insert("target",QJsonObject{{"kind","node"},{"id",id}});document.insert("default_policy",entity);
        return applyPolicyDocument(document.toVariantMap());
    }
    if(nodeBusy())return false;
    if(processAlive()&&!activeNodeId().isEmpty()&&!apiHealthy()){m_nodeError=QStringLiteral("控制接口未就绪，不能切换节点。");emit selectionChanged();return false;}
    const bool active=processAlive()&&!activeNodeId().isEmpty();
    if(active&&id.isEmpty()){m_nodeError=QStringLiteral("连接期间不能清空节点选择；请先断开连接。");emit selectionChanged();return false;}
    if(!id.isEmpty()) {
        // A running session owns its original node snapshot. A refreshed or
        // newly imported node only becomes eligible after an explicit reconnect.
        auto candidate=active?m_options:EngineStartOptions{};
        if(!active){candidate.nodes=availableNodes();candidate.routingMode="global";}
        candidate.selectedNodeId=id;candidate.directSession=false;
        // DIRECT bypasses node translation for traffic, but a saved selection
        // must still be eligible when the user later leaves explicit DIRECT.
        if(candidate.routingMode=="direct")candidate.routingMode="global";
        QJsonObject configuration;const auto reason=RustCoreEngine::configuration(candidate,&configuration);
        if(!reason.isEmpty()){m_nodeError=reason;emit selectionChanged();return false;}
    }
    if(active&&activeNodeId()!=id){
        m_previousSelection=activeNodeId();m_pendingSelection=id;
    }
    m_nodeError.clear();const bool ok=m_store.select(id);
    if(!ok){m_pendingSelection.clear();m_previousSelection.clear();}
    if(ok&&active&&activeNodeId()!=id){
        m_engine->selectNode(id);
    }
    emit selectionChanged();emit statusChanged();return ok&&m_store.selectedId()==id;
}
void EngineController::rollbackPendingSelection(const QString &reason) {
    if(m_pendingSelection.isEmpty())return;
    const auto previous=m_previousSelection;m_pendingSelection.clear();m_previousSelection.clear();
    m_nodeError=m_store.select(previous)?reason:QStringLiteral("节点切换失败，原出口保持运行；无法恢复保存的选择：")+m_store.error();
    emit selectionChanged();emit statusChanged();
}
void EngineController::connectNode(const QString &id) {
    if(m_shuttingDown)return;
    if(m_engine->status().tunRecoveryRequired){m_nodeError=m_engine->status().message;emit selectionChanged();return;}
    if(m_store.configurationV2()){
        const auto target=m_policyDocument.value("default_policy").toObject().value("target").toObject();
        if(!id.isEmpty()&&(target.value("kind")!=QJsonValue("node")||target.value("id")!=QJsonValue(id))){
            m_policyError=QStringLiteral("请先在默认策略中保存出口，再连接。");emit policyChanged();return;
        }
        connectConfiguredPolicy();return;
    }
    if(id.isEmpty()){if(!nodeBusy())startConfiguredSession();return;}
    if(nodeBusy() || !chooseNode(id))return;
    if(processAlive() && !activeNodeId().isEmpty())return;
    // Selection checks node eligibility in isolation. Starting a session must
    // also check the user's actual routing and network options before changing
    // engine state. Do not silently replace saved rule mode with global mode.
    auto candidate=m_options;
    candidate.nodes=availableNodes();candidate.selectedNodeId=id;candidate.directSession=false;
    QJsonObject configuration;
    m_nodeError=RustCoreEngine::configuration(candidate,&configuration);
    if(!m_nodeError.isEmpty()){
        m_connectionRequested=false;emit selectionChanged();emit statusChanged();return;
    }
    m_connectionRequested=true;
    m_options.nodes=availableNodes();m_options.selectedNodeId=id;m_options.directSession=false;
    if(processAlive()){m_restartPending=true;m_engine->stop();}
    else m_engine->start(m_options);
}
void EngineController::startConfiguredSession() {
    if(m_shuttingDown||m_stopPhase!=StopPhase::Idle||m_stopAfterPolicy||m_startAfterProbes)return;
    if(m_engine->status().tunRecoveryRequired){m_nodeError=m_engine->status().message;emit selectionChanged();return;}
    if(m_store.configurationV2()){
        if(m_policyBusy||m_store.configurationRecoveryRequired()||m_policyDocument.isEmpty()){
            m_policyError=QStringLiteral("配置仍在保存或恢复，未启动连接。");emit policyChanged();return;
        }
        auto candidate=m_options;candidate.nodes=availableNodes();candidate.policyDocument=m_policyDocument;
        candidate.configurationStoreId=m_store.configurationStoreId();candidate.configurationRevision=m_store.configurationRevision();
        const auto saved=m_store.configurationReceipt();candidate.configurationDigest=saved.value("plan_digest").toString();
        candidate.configurationRequestId=newPolicyId();candidate.routingMode=m_policyDocument.value("mode").toString();candidate.directSession=candidate.routingMode=="direct";
        QJsonObject runtime;const auto error=RustCoreEngine::configurationV2(candidate,m_policyDocument,&runtime);
        if(!error.isEmpty()){m_policyError=error;emit policyChanged();return;}
        m_options=candidate;m_connectionRequested=true;m_nodeError.clear();m_policyError.clear();
        if(candidate.tunEnabled&&m_tests.busy()){
            // These workers were created before capture and may own unbound
            // sockets. Complete cancellation before admitting the TUN start.
            // Only the connection intent resumes; the cancelled batch does not.
            ++m_probeStartGeneration;m_startAfterProbes=true;m_probeStartPosted=false;
            m_tests.cancel();emit statusChanged();return;
        }
        m_engine->start(candidate);emit statusChanged();return;
    }
    // An absent/deleted subscription selection is not authorization to bypass
    // proxies. DIRECT is an explicit routing mode, never the empty-ID default.
    if(m_store.selectedId().isEmpty()&&m_options.routingMode!="direct") {
        m_nodeError=QStringLiteral("未选择可用节点；请选择节点或明确启用直接连接模式。未自动切换 DIRECT。");emit selectionChanged();emit statusChanged();return;
    }
    auto candidate=m_options;
    candidate.nodes=availableNodes();candidate.selectedNodeId=m_store.selectedId();
    candidate.directSession=candidate.routingMode=="direct";
    QJsonObject configuration;
    const auto reason=RustCoreEngine::configuration(candidate,&configuration);
    if(!reason.isEmpty()){
        m_nodeError=reason;emit selectionChanged();emit statusChanged();return;
    }
    m_nodeError.clear();
    m_connectionRequested=true;
    m_options.nodes=availableNodes();m_options.selectedNodeId=m_store.selectedId();
    m_options.directSession=m_options.routingMode=="direct";
    if(processAlive()){cancelSystemProxyCheck();m_systemProxy.disable();m_restartPending=true;m_engine->stop();}
    else m_engine->start(m_options);
    emit statusChanged();
}
void EngineController::testNode(const QUrl &url) { if(!nodeBusy())m_engine->probeNode(url); }
EngineStartOptions EngineController::nodeProbeOptions() const {
    auto options=m_options;options.nodes=availableNodes();
    const auto status=m_engine->status();options.internalProbePhysicalEgress=status.tunCapturePossible&&!status.tunRecoveryRequired;
    return options;
}
bool EngineController::nodeProbeReady(){
    if(m_shuttingDown)return false;
    if(m_engine->status().tunRecoveryRequired){m_nodeError=QStringLiteral("TUN 网络恢复尚未确认，请先完成恢复后重新测速。");emit selectionChanged();return false;}
    if(m_policyBusy||busy()||m_store.configurationRecoveryRequired()||m_policyState=="reconciling"){
        m_nodeError=QStringLiteral("正在切换、撤销或恢复节点，等待配置与测试内核释放后可重新测速。");emit selectionChanged();return false;
    }
    return true;
}
void EngineController::testAllNodes(const QUrl &url) { if(!nodeProbeReady())return;const auto options=nodeProbeOptions();QStringList ids;for(const auto &node:options.nodes)ids.append(node.id);m_tests.start(options,ids,url); }
void EngineController::testNodes(const QStringList &ids,const QUrl &url) { if(!nodeProbeReady())return;m_tests.start(nodeProbeOptions(),ids,url); }
bool EngineController::testNodesIfStale(const QStringList &ids,const QUrl &url) {
    if(m_controlledAcceptance||ids.isEmpty()||m_tests.busy()||m_tests.hasFreshResults(ids,url)||!nodeProbeReady())return false;
    m_tests.start(nodeProbeOptions(),ids,url);return true;
}
void EngineController::testSelectedNode(const QString &id,const QUrl &url) { if(!nodeProbeReady())return;m_tests.refreshNode(nodeProbeOptions(),id,url); }
void EngineController::disconnectNode() { stop(); }

void EngineController::setRoutingMode(const QString &mode) {
    if(mode!="rule"&&mode!="global"&&mode!="direct")return;
    if(m_store.configurationV2()){
        auto document=m_policyDocument;document.insert("mode",mode);
        if(!applyPolicyDocument(document.toVariantMap()))m_routingError=m_policyError;emit statusChanged();return;
    }
    if(m_options.meteredNetwork&&mode!="rule"){m_routingError=QStringLiteral("请先关闭计费网络模式，再更改出站模式。");emit statusChanged();return;}
    if(busy()||routingBusy()||nodeBusy()||(processAlive()&&!connected())) {
        m_routingError=QStringLiteral("请等待当前操作完成，并连接节点后再切换运行模式。");emit statusChanged();return;
    }
    if(processAlive()){
        auto candidate=m_options;candidate.routingMode=mode;candidate.directSession=mode=="direct";
        candidate.nodes=availableNodes();candidate.selectedNodeId=m_store.selectedId();
        QJsonObject configuration;const auto reason=RustCoreEngine::configuration(candidate,&configuration);
        if(!reason.isEmpty()){m_routingError=reason;emit statusChanged();return;}
    }
    m_routingError.clear();m_options.routingMode=mode;
    m_options.directSession=mode=="direct";
    QSettings().setValue("Proxy/routingMode",mode);
    if(processAlive())m_engine->setRoutingMode(mode);
    emit statusChanged();
}
void EngineController::cancelSystemProxyCheck() {
    ++m_proxyCheckGeneration;m_proxyChecking=false;m_proxyEnableRequest=0;m_systemProxy.cancelEnable();
    if(m_proxyCheckSocket){auto *socket=m_proxyCheckSocket.data();m_proxyCheckSocket=nullptr;socket->disconnect(this);socket->abort();socket->deleteLater();}
}
QString EngineController::systemProxySessionError(const ProxyEngine::Status &status) const {
    // A failed outbound is not a dead listener. Keep this check structural so
    // the tagged probe can report its actual DNS/TLS failure (and be retried).
    if(status.state!=ProxyEngine::State::Running||!status.processAlive||!status.apiHealthy||status.proxyPort<1)
        return QStringLiteral("内核与代理端口尚未健康，未接管系统代理。");
    if(m_store.configurationV2()){
        const auto saved=m_store.configurationReceipt(),actual=status.configurationReceipt;
        if(actual.value("store_id")!=saved.value("store_id")||actual.value("applied_revision")!=saved.value("saved_revision")||
           actual.value("plan_digest")!=saved.value("plan_digest")||actual.value("applied_mode")!=m_policyDocument.value("mode")||
           actual.value("transaction_state").toString("idle")!="idle")
            return QStringLiteral("内核运行回执与已保存策略尚未一致，未接管系统代理。");
    }else if(!status.directSession&&status.selectedNodeId.isEmpty())return QStringLiteral("未配置有效出口，未接管系统代理。");
    return {};
}
void EngineController::failSystemProxyRequest(const QString &error) {
    m_routingError=error;m_proxyRequested=false;cancelSystemProxyCheck();
    const auto status=m_engine->status();
    if(status.tunEnabled||status.tunCapturePossible){m_systemProxy.disable();emit statusChanged();}else stop();
}
void EngineController::setSystemProxy(bool enabled) {
    if(m_shuttingDown)return;
    if(!enabled){
        if(m_tunTransition){m_tunTransition->proxyIntent=false;m_proxyRequested=false;cancelSystemProxyCheck();emit statusChanged();return;}
        const auto status=m_engine->status();
        if(status.tunEnabled||status.tunCapturePossible){
            m_proxyRequested=false;cancelSystemProxyCheck();m_systemProxy.disable();emit statusChanged();return;
        }
        m_routingError.clear();m_diagnostics.noteEvent(QStringLiteral("Swirl 操作"),QStringLiteral("用户请求关闭 Swirl 代理，恢复已接管的系统设置并停止内核。"));stop();return;
    }
    if(m_systemProxy.owned()||m_systemProxy.busy()||m_proxyChecking)return;
    if(m_policyBusy||busy()||m_imports.busy()||m_store.saving()){
        if(!m_proxyRequested){m_routingError=QStringLiteral("请等待当前配置或内核操作完成，再开启代理。");emit statusChanged();}
        return;
    }
    if(m_policyMigrationRequired||!m_store.configurationV2()){
        m_routingError=QStringLiteral("请先在策略页确认并保存策略，再从活动页开启代理。");emit statusChanged();return;
    }
    if(m_store.configurationRecoveryRequired()){
        m_routingError=QStringLiteral("配置需要恢复，未开启代理或修改系统设置。");emit statusChanged();return;
    }
    m_systemProxy.refresh();
    if(!m_systemProxy.stateReadError().isEmpty()){m_routingError=m_systemProxy.stateReadError();emit statusChanged();return;}
    m_routingError.clear();m_proxyRequested=true;
    m_diagnostics.noteEvent(QStringLiteral("Swirl 操作"),QStringLiteral("用户请求开启 Swirl 代理，启动已保存策略并检查系统接管条件。"));
    const auto s=m_engine->status();
    if(!s.processAlive){
        startConfiguredSession();
        if(!processAlive()&&!busy()){
            const auto error=!m_policyError.isEmpty()?m_policyError:!m_nodeError.isEmpty()?m_nodeError:QStringLiteral("内核未能启动，未修改系统代理。");
            failSystemProxyRequest(error);
        }
        return;
    }
    const auto error=systemProxySessionError(s);if(!error.isEmpty()){failSystemProxyRequest(error);return;}
    m_proxyChecking=true;const auto generation=++m_proxyCheckGeneration;emit statusChanged();
    auto *socket=new QTcpSocket(this);m_proxyCheckSocket=socket;socket->setProxy(QNetworkProxy::NoProxy);
    auto *timer=new QTimer(socket);timer->setSingleShot(true);timer->start(1500);
    connect(socket,&QTcpSocket::connected,this,[this,socket,timer,s,generation] {
        if(generation!=m_proxyCheckGeneration){socket->deleteLater();return;}
        socket->disconnect(this);socket->abort();timer->start(12000);
        // A queued worker snapshot can repeat the first failure while the
        // alternate HTTPS probe is starting. Only accept the current attempt.
        const quint64 firstTag=(quint64(1)<<63)|(generation<<1);
        auto expectedTag=std::make_shared<quint64>(firstTag);
        connect(m_engine.get(),&ProxyEngine::probeRequestRejected,socket,[this,socket,generation,expectedTag](quint64 rejected,const QString &code){
            if(generation==m_proxyCheckGeneration&&m_proxyCheckSocket==socket&&rejected==*expectedTag)
                failSystemProxyRequest(QStringLiteral("出口验证未能启动，未修改 Windows 系统代理：")+code);
        });
        connect(m_engine.get(),&ProxyEngine::statusChanged,socket,[this,socket,timer,s,generation,firstTag,expectedTag]{
        if(generation!=m_proxyCheckGeneration||m_proxyCheckSocket!=socket)return;
        const auto tag=*expectedTag;
        const auto now=m_engine->status();
        if(!m_proxyRequested)return;
        const auto error=systemProxySessionError(now);
        if(!error.isEmpty()||now.processId!=s.processId||now.proxyPort!=s.proxyPort||now.sessionId!=s.sessionId||
           now.configurationReceipt.value("generation")!=s.configurationReceipt.value("generation")){
            failSystemProxyRequest(error.isEmpty()?QStringLiteral("内核会话已变化，未使用旧端口检查结果接管系统代理。"):error);return;
        }
        if(now.probeRequestTag!=tag||now.nodeBusy||now.requestState==ProxyEngine::RequestState::InProgress||now.requestState==ProxyEngine::RequestState::NotTested)return;
        const bool structuralProbeFailure = now.probeFailureCode == QStringLiteral("DefaultUnconfigured")
            || now.probeFailureCode == QStringLiteral("MissingTarget")
            || now.probeFailureCode == QStringLiteral("PolicyUnavailable")
            || now.probeFailureCode == QStringLiteral("DirectModeDisabled")
            || now.probeFailureCode == QStringLiteral("ProbeUrlInvalid");
        if(now.requestState!=ProxyEngine::RequestState::Succeeded
           &&tag==firstTag
           &&!now.probeFailureCode.isEmpty()
           &&!structuralProbeFailure
           &&now.nodeHealth!=ProxyEngine::NodeHealth::Unavailable
           &&m_proxyProbeUrl==QUrl(QStringLiteral("https://cp.cloudflare.com/generate_204"))){
            *expectedTag=firstTag+1;
            timer->start(8000);
            m_engine->probeNodeTagged(QUrl(QStringLiteral("https://www.gstatic.com/generate_204")),*expectedTag);
            return;
        }
        timer->stop();m_proxyCheckSocket=nullptr;socket->disconnect();socket->deleteLater();
        if(now.requestState!=ProxyEngine::RequestState::Succeeded){
            failSystemProxyRequest(QStringLiteral("真实 HTTPS 出口验证失败，未修改 Windows 系统代理：")+now.nodeMessage);return;
        }
        const auto port=m_captureProxyPort>0?m_captureProxyPort:s.proxyPort;
        // The capture relay is also a Swirl-owned loopback endpoint. Do
        // not rediscover it as an external proxy after the core stops.
        m_imports.rememberOwnedProxyPort(port);
        m_proxyEnableRequest=m_systemProxy.requestEnable(port,s.processId,[this,s,generation,port,tag] {
            const auto current=m_engine->status();
            return !m_shuttingDown&&m_proxyRequested&&generation==m_proxyCheckGeneration&&
                current.processId==s.processId&&current.proxyPort==s.proxyPort&&current.sessionId==s.sessionId&&
                current.configurationReceipt.value("generation")==s.configurationReceipt.value("generation")&&
                current.probeRequestTag==tag&&current.requestState==ProxyEngine::RequestState::Succeeded&&current.nodeHealth!=ProxyEngine::NodeHealth::Unavailable&&
                port==(m_captureProxyPort>0?m_captureProxyPort:current.proxyPort)&&systemProxySessionError(current).isEmpty();
        });
        if(!m_proxyEnableRequest){
            failSystemProxyRequest(m_systemProxy.error().isEmpty()?QStringLiteral("系统代理接管失败，已停止本次开启。"):m_systemProxy.error());return;
        }
        emit statusChanged();
        });
        m_engine->probeNodeTagged(m_proxyProbeUrl,firstTag);
    });
    const auto failed=[this,socket,timer,generation] {
        if(generation!=m_proxyCheckGeneration||!m_proxyChecking||m_proxyCheckSocket!=socket)return;
        timer->stop();socket->deleteLater();m_proxyCheckSocket=nullptr;
        failSystemProxyRequest(QStringLiteral("本机代理或真实出口验证超时，未修改 Windows 系统代理。"));
    };
    connect(timer,&QTimer::timeout,this,failed);
    connect(socket,&QTcpSocket::errorOccurred,this,[failed](QAbstractSocket::SocketError){failed();});
    socket->connectToHost(QHostAddress::LocalHost,quint16(m_captureProxyPort>0?m_captureProxyPort:s.proxyPort));
}
void EngineController::toggleSystemProxy() {
    if(m_shuttingDown)return;
    setSystemProxy(!(m_proxyRequested||m_systemProxy.owned()||m_proxyChecking||m_systemProxy.busy()));
}
QString EngineController::proxyEnvironmentAdvice() const {
    return QStringLiteral("从新的 PowerShell 会话启动支持代理变量的应用：\n"
        "$env:HTTP_PROXY='http://127.0.0.1:%1'\n$env:HTTPS_PROXY='http://127.0.0.1:%1'\n"
        "$env:ALL_PROXY='http://127.0.0.1:%1'\n$env:NO_PROXY='localhost,127.0.0.1,::1'\n"
        "Codex 是否读取系统代理或这些变量取决于具体版本。完全退出后从该会话重新启动，已有进程不会自动继承。"
        "忽略系统代理的应用可先在概览配置 TUN，再从活动页开启代理并授权；实际接管以 TUN 运行状态为准。"
        "本页只提供建议，不写入环境变量、.codex 配置文件或密钥。").arg(m_options.proxyPort);
}

bool EngineController::networkEditAllowed() {
    if(m_moduleOverlayActive){m_networkError=QStringLiteral("请先停用已启用的配置模块，再编辑基础网络配置。");emit optionsChanged();return false;}
    if(!canStart()){m_networkError=QStringLiteral("请先断开引擎，再修改 DNS、规则或策略组。");emit optionsChanged();return false;}
    m_networkError.clear();return true;
}

QVariantMap EngineController::networkConfigurationSnapshot() const {return {{"dns",m_options.dnsConfig},{"rules",m_options.customRules},{"groups",m_options.customGroups}};}
bool EngineController::validateNetworkConfiguration(const QVariantMap &input,QVariantMap *canonical,const QList<ProxyNode> *candidateNodes) {
    for(const auto &key:input.keys())if(!QStringList{"dns","rules","groups"}.contains(key)){m_networkError=QStringLiteral("不支持的配置覆盖字段：")+key;emit optionsChanged();return false;}
    const auto reject=[&](const QString &message){m_networkError=message;emit optionsChanged();return false;};
    if(input.contains("dns")&&!QJsonValue::fromVariant(input.value("dns")).isObject())return reject(QStringLiteral("DNS 配置必须为对象。"));
    if(input.contains("groups")&&!QJsonValue::fromVariant(input.value("groups")).isArray())return reject(QStringLiteral("策略组必须为数组。"));
    QStringList rules;
    if(input.contains("rules")) {
        const auto raw=QJsonValue::fromVariant(input.value("rules"));if(!raw.isArray())return reject(QStringLiteral("规则必须为字符串数组。"));
        for(const auto &rule:raw.toArray()){if(!rule.isString())return reject(QStringLiteral("规则必须为字符串。"));rules.append(rule.toString());}
    }
    const auto dns=input.value("dns").toMap();const auto groups=input.value("groups").toList();
    const auto error=RustCoreEngine::validateNetworkConfiguration(candidateNodes?*candidateNodes:m_store.nodes(),dns,rules,groups);
    if(!error.isEmpty())return reject(error);
    if(canonical)*canonical={{"dns",dns},{"rules",rules},{"groups",groups}};m_networkError.clear();return true;
}

bool EngineController::replaceNetworkConfiguration(const QVariantMap &input) {
    if(!canStart()){m_networkError=QStringLiteral("请先断开引擎，再应用或停用配置覆盖。");emit optionsChanged();return false;}
    QVariantMap canonical;if(!validateNetworkConfiguration(input,&canonical))return false;const auto previous=networkConfigurationSnapshot();
    m_options.dnsConfig=canonical.value("dns").toMap();m_options.customRules=canonical.value("rules").toStringList();m_options.customGroups=canonical.value("groups").toList();
    if(saveNetworkConfiguration()){updateRoutingFlags();return true;}m_options.dnsConfig=previous.value("dns").toMap();m_options.customRules=previous.value("rules").toStringList();m_options.customGroups=previous.value("groups").toList();emit optionsChanged();return false;
}
QJsonObject EngineController::serializedNetworkConfiguration(const EngineStartOptions *candidate) {
    const auto &options=candidate?*candidate:m_options;
    const auto protectedPassword=options.lanPassword.isEmpty()?QByteArray():protectLanPassword(options.lanPassword.toUtf8(),false);
    if(!options.lanPassword.isEmpty()&&protectedPassword.isEmpty()){m_networkError=QStringLiteral("无法加密局域网代理密码。");return {};}
    auto snapshot=QJsonObject{{"schema",1},{"metered",options.meteredNetwork},{"meteredAllowlist",QJsonArray::fromStringList(options.meteredAllowlist)},{"tunBeforeMetered",m_tunBeforeMetered},{"modeBeforeMetered",m_modeBeforeMetered},{"allowLan",false},{"lanConfiguration",QJsonObject::fromVariantMap(options.lanConfiguration)},{"lanUsername",options.lanUsername},{"lanPasswordProtected",QString::fromLatin1(protectedPassword.toBase64())},{"tun",options.tunEnabled},{"dns",QJsonObject::fromVariantMap(options.dnsConfig)},
        {"rules",QJsonArray::fromStringList(options.customRules)},{"groups",QJsonArray::fromVariantList(options.customGroups)}};
    if(m_nativeDocumentRouting)snapshot.insert("nativeDocumentRouting",true);
    if(!options.policyDocument.isEmpty())snapshot.insert("policyDocumentV2",options.policyDocument);
    const auto original=m_store.networkConfiguration().value("importedConfiguration");
    if(!original.isUndefined())snapshot.insert("importedConfiguration",original);
    const auto outcomes=m_store.networkConfiguration().value("subscriptionImportResults");
    if(outcomes.isObject())snapshot.insert("subscriptionImportResults",outcomes);
    const auto activeSource=m_store.networkConfiguration().value("activeSubscriptionId");
    if(!activeSource.isUndefined())snapshot.insert("activeSubscriptionId",activeSource);
    const auto sourcePolicies=m_store.networkConfiguration().value("subscriptionPolicySnapshots");
    if(sourcePolicies.isObject())snapshot.insert("subscriptionPolicySnapshots",sourcePolicies);
    return snapshot;
}
bool EngineController::saveNetworkConfiguration() {
    const auto snapshot=serializedNetworkConfiguration();
    if(snapshot.isEmpty() || !m_store.saveNetworkConfiguration(snapshot)) {
        if(!snapshot.isEmpty())m_networkError=m_store.error();emit optionsChanged();return false;
    }
    emit optionsChanged();emit statusChanged();return true;
}
bool EngineController::commitRoutingConfiguration(const QStringList &rules,const QVariantList &groups) {
    const auto error=RustCoreEngine::validateNetworkConfiguration(m_store.nodes(),m_options.dnsConfig,rules,groups,m_smartRoutingEligible&&!m_nativeDocumentRouting&&!rules.isEmpty());
    if(!error.isEmpty()){m_networkError=error;emit optionsChanged();return false;}
    if(rules==m_options.customRules&&groups==m_options.customGroups){emit optionsChanged();return true;}
    // Validate and durably save the candidate before publishing it to QML.
    // A failed QSaveFile commit must not expose even a transient edited state.
    auto snapshot=serializedNetworkConfiguration();
    if(snapshot.isEmpty()){emit optionsChanged();return false;}
    snapshot["rules"]=QJsonArray::fromStringList(rules);
    snapshot["groups"]=QJsonArray::fromVariantList(groups);
    if(!m_store.saveNetworkConfiguration(snapshot)){m_networkError=m_store.error();emit optionsChanged();return false;}
    m_options.customRules=rules;m_options.customGroups=groups;updateRoutingFlags();
    emit optionsChanged();emit statusChanged();return true;
}
bool EngineController::importNodesAndConfiguration(const QList<ProxyNode> &incoming,const QString &sourceId,const QVariantMap &input,const QJsonObject &original,const QString &sourceFormat,bool *candidateValidationFailed) {
    if(candidateValidationFailed)*candidateValidationFailed=false;
    // Only this owner may apply while its importer is busy. Existing active
    // sessions and module overlays must never be reconfigured underneath them.
    if(m_shuttingDown || busy() || processAlive() || m_moduleOverlayActive) {
        m_networkError=QStringLiteral("请先断开引擎并停用模块，再导入完整网络配置。");return false;
    }
    NodeStore::ImportPlan plan;
    if(!m_store.prepareImport(incoming,sourceId,&plan)){m_networkError=m_store.error();return false;}
    // Only this validation phase may be reduced to nodes after Rust has
    // separately audited the entire original. Busy/ownership/store/I/O errors
    // must never be mistaken for compatibility errors or trigger a second save.
    if(candidateValidationFailed)*candidateValidationFailed=true;
    auto mapped=input;
    const auto importMetadata=QJsonObject::fromVariantMap(mapped.take("importMetadata").toMap());
    // A subscription profile without DNS instructions must not erase the
    // user's secure resolver/hosts configuration and fall back to the system.
    if(!mapped.contains("dns"))mapped["dns"]=m_options.dnsConfig;
    // Refreshing the same provider retains a valid manual choice. A different
    // provider (or an unowned pasted document) cannot inherit another profile's
    // selection merely by using the same group name.
    QHash<QString,QString> previousChoices;
    const auto previousOwner=m_store.networkConfiguration().value("importedConfiguration").toObject().value("sourceId").toString();
    if(!sourceId.isEmpty() && previousOwner==sourceId)for(const auto &entry:m_options.customGroups) {
        const auto group=entry.toMap();const auto members=group.value("proxies").toStringList();
        if(group.value("type").toString()=="select" && !members.isEmpty())
            previousChoices.insert(group.value("name").toString(),group.value("default-selected",members.first()).toString());
    }
    QVariantList groups;const auto names=plan.nameToId();
    for(auto it=names.cbegin();it!=names.cend();++it)if(it.value().isEmpty()) {
        m_networkError=QStringLiteral("完整配置按名称引用了歧义节点；请为不同节点设置不同名称。旧节点与网络配置保持不变。");return false;
    }
    QSet<QString> groupNames;for(const auto &entry:input.value("groups").toList())groupNames.insert(entry.toMap().value("name").toString());
    for(const auto &reserved:QStringList{"DIRECT","REJECT","SWIRL","GLOBAL"})if(names.contains(reserved)) {
        m_networkError=QStringLiteral("节点名称与保留策略名称冲突；未应用配置。");return false;
    }
    for(const auto &entry:input.value("groups").toList()) {
        auto group=entry.toMap();
        if(names.contains(group.value("name").toString())){m_networkError=QStringLiteral("节点与策略组名称冲突；未应用配置。");return false;}
        const auto raw=QJsonValue::fromVariant(group.value("proxies"));
        if(!raw.isArray()){m_networkError=QStringLiteral("策略组成员必须为字符串数组。");return false;}
        QStringList members;
        for(const auto &value:raw.toArray()) {
            if(!value.isString()){m_networkError=QStringLiteral("策略组成员必须为字符串。");return false;}
            const auto name=value.toString();
            if(!names.contains(name)&&!groupNames.contains(name)&&name!="DIRECT"&&name!="REJECT") {
                m_networkError=QStringLiteral("完整订阅引用了文档外的节点或策略；未应用配置。");return false;
            }
            members.append(names.value(name,name));
        }
        group["proxies"]=members;
        if(group.contains("default-selected")) {
            if(group.value("default-selected").metaType().id()!=QMetaType::QString){m_networkError=QStringLiteral("默认策略必须为字符串。");return false;}
            const auto name=group.value("default-selected").toString();
            if(!raw.toArray().contains(QJsonValue(name))){m_networkError=QStringLiteral("默认策略必须使用文档中声明的成员名称。");return false;}
            group["default-selected"]=names.value(name,name);
        }else if(group.value("type").toString()=="select") {
            const auto previous=previousChoices.value(group.value("name").toString());
            if(!previous.isEmpty() && members.contains(previous) && previous!=members.first())group["default-selected"]=previous;
        }
        groups.append(group);
    }
    if(input.contains("groups")) {
        if(!QJsonValue::fromVariant(input.value("groups")).isArray()){m_networkError=QStringLiteral("策略组必须为数组。");return false;}
        mapped["groups"]=groups;
    }
    // Resolve only this document's node names to final persisted UUIDs. Never
    // accept arbitrary stored UUIDs/names or the editor's SWIRL alias from a
    // document: those could select a node belonging to a different provider.
    const auto rawRules=QJsonValue::fromVariant(input.value("rules"));
    if(rawRules.isArray()) {
        QJsonArray rules;
        for(const auto &value:rawRules.toArray()) {
            if(!value.isString()){rules.append(value);continue;} // Shared validator reports the type error.
            auto parts=routingRuleFields(value.toString());const auto targetIndex=routingRuleTargetIndex(parts);
            const auto target=parts.value(targetIndex);
            if(names.contains(target)) {
                parts[targetIndex]=names.value(target);rules.append(parts.join(','));
            }else if(target=="DIRECT"||target=="REJECT"||(groupNames.contains(target)&&target!="SWIRL"&&target!="GLOBAL"))rules.append(value);
            else {
                m_networkError=QStringLiteral("订阅规则只能引用本文件声明的节点、策略组、DIRECT 或 REJECT；未应用配置。");return false;
            }
        }
        mapped["rules"]=rules.toVariantList();
    }
    QVariantMap canonical;const auto nodes=plan.nodes();
    if(!validateNetworkConfiguration(mapped,&canonical,&nodes))return false;
    if(candidateValidationFailed)*candidateValidationFailed=false;
    const auto previous=networkConfigurationSnapshot();const bool previousNative=m_nativeDocumentRouting,previousSmart=m_options.smartRouting,previousPrivate=m_options.nativePrivateRouting;
    if(!original.isEmpty()){m_nativeDocumentRouting=true;m_options.smartRouting=false;m_options.nativePrivateRouting=false;}
    m_options.dnsConfig=canonical.value("dns").toMap();m_options.customRules=canonical.value("rules").toStringList();m_options.customGroups=canonical.value("groups").toList();
    auto snapshot=serializedNetworkConfiguration();
    if(!snapshot.isEmpty() && !original.isEmpty())snapshot.insert("importedConfiguration",QJsonObject{{"format",sourceFormat},{"sourceId",sourceId},{"configuration",original},{"metadata",importMetadata}});
    if(!snapshot.isEmpty()&&m_imports.automaticImport())snapshot=recordSubscriptionOutcome(snapshot,sourceId,sourceFormat,"full",profileMetadataNotice(importMetadata),importMetadata);
    if(snapshot.isEmpty() || !m_store.commitImport(plan,snapshot)) {
        if(!snapshot.isEmpty())m_networkError=m_store.error();
        m_nativeDocumentRouting=previousNative;m_options.smartRouting=previousSmart;m_options.nativePrivateRouting=previousPrivate;
        m_options.dnsConfig=previous.value("dns").toMap();m_options.customRules=previous.value("rules").toStringList();m_options.customGroups=previous.value("groups").toList();emit optionsChanged();return false;
    }
    m_networkError.clear();emit optionsChanged();emit statusChanged();return true;
}
bool EngineController::configureDns(const QVariantMap &input) {
    if(!networkEditAllowed())return false;
    // The existing settings page sends its visible fields only. Preserve an
    // imported query policy unless the caller explicitly supplies a replacement.
    auto requested=input;
    if(!requested.contains("queryFamily") && m_options.dnsConfig.contains("queryFamily"))
        requested.insert("queryFamily",m_options.dnsConfig.value("queryFamily"));
    QJsonObject validatedDns;const auto error=SwirlRustDns::configuration(requested,&validatedDns);
    if(!error.isEmpty()){m_networkError=error;emit optionsChanged();return false;}
    const auto mode=input.value("mode",0).toInt();
    if(mode<0||mode>2){m_networkError=QStringLiteral("无效 DNS 模式。");emit optionsChanged();return false;}
    QStringList servers;
    const auto raw=input.value("servers").toString();
    for(const auto &part:raw.split(',',Qt::SkipEmptyParts)) {
        const auto server=part.trimmed();
        if(QHostAddress(server).isNull()){m_networkError=QStringLiteral("DNS 服务器必须是 IPv4 或 IPv6 地址。");emit optionsChanged();return false;}
        servers.append(server);
    }
    if(mode==2&&servers.isEmpty()){m_networkError=QStringLiteral("请填写自定义 DNS 服务器。");emit optionsChanged();return false;}
    const auto encrypted=input.value("encrypted").toString().trimmed();
    if(!encrypted.isEmpty()) {
        const QUrl url(encrypted);
        if(!url.isValid()||url.host().isEmpty()||!url.userInfo().isEmpty()||url.hasFragment()||
           !QStringList{"https","tls","tcp"}.contains(url.scheme())||encrypted.size()>2048) {
            m_networkError=QStringLiteral("加密 DNS 地址必须使用 https://、tls:// 或 tcp://。");emit optionsChanged();return false;
        }
    }
    QVariantList hosts;
    for(const auto &entry:input.value("hosts").toList()) {
        const auto row=entry.toMap();const auto name=row.value("name").toString().trimmed();
        const auto value=row.value("value").toString().trimmed();
        if(name.isEmpty()||name.size()>253||!QRegularExpression("^[A-Za-z0-9_.\\*-]+$").match(name).hasMatch()||QHostAddress(value).isNull()) {
            m_networkError=QStringLiteral("本地 DNS 映射必须包含有效域名和 IP 地址。");emit optionsChanged();return false;
        }
        hosts.append(QVariantMap{{"id",name},{"name",name},{"value",value},{"server",row.value("server")},{"comment",row.value("comment")}});
    }
    QVariantMap configured{{"mode",mode},{"servers",servers.join(',')},{"encrypted",encrypted},{"hosts",hosts},
        {"useHosts",input.value("useHosts",true).toBool()},{"respectRules",input.value("respectRules",false).toBool()}};
    if(requested.contains("queryFamily"))configured.insert("queryFamily",requested.value("queryFamily"));
    if(m_store.configurationV2()){auto candidate=m_options;candidate.nodes=availableNodes();candidate.dnsConfig=configured;return applyPolicyConfiguration(m_policyDocument,candidate);}
    const auto before=m_options.dnsConfig;m_options.dnsConfig=configured;
    if(saveNetworkConfiguration())return true;m_options.dnsConfig=before;emit optionsChanged();return false;
}
bool EngineController::saveRoutingRule(const QString &type,const QString &pattern,const QString &policy,int index) {
    if(m_store.configurationV2()){
        auto rules=m_policyDocument.value("custom_rules").toArray();
        const auto reject=[this]{m_networkError=QStringLiteral("规则类型、稳定出口 ID 或编辑位置无效；未应用修改。");emit optionsChanged();return false;};
        if(index<-1||index>=rules.size()||(index<0&&rules.size()>=1000)||type=="MATCH")return reject();
        auto matcher=legacyMatcher(type,pattern.trimmed());if(matcher.isEmpty())return reject();
        QJsonObject target;
        if(policy=="DIRECT")target={{"kind","direct"}};
        else if(policy=="REJECT")target={{"kind","reject"}};
        else if(policy.startsWith("node:")&&!QUuid(policy.mid(5)).isNull())target={{"kind","node"},{"id",policy.mid(5)}};
        else if(policy.startsWith("group:")&&!QUuid(policy.mid(6)).isNull())target={{"kind","group"},{"id",policy.mid(6)}};
        else return reject();
        int priority=1;for(const auto &entry:rules)priority=qMax(priority,entry.toObject().value("priority").toInt()+1);
        auto rule=index>=0?rules[index].toObject():QJsonObject{{"id",newPolicyId()},{"name",QStringLiteral("自定义规则")},{"enabled",true},{"priority",priority}};
        const auto oldMatcher=rule.value("matcher").toObject();
        if(matcher.value("type")==QJsonValue("cidr")&&oldMatcher.value("type")==QJsonValue("cidr")&&oldMatcher.contains("resolve"))matcher.insert("resolve",oldMatcher.value("resolve"));
        rule.insert("matcher",matcher);rule.insert("target",target);
        if(index>=0)rules[index]=rule;else rules.append(rule);
        auto document=m_policyDocument;document.insert("custom_rules",rules);const bool accepted=applyPolicyDocument(document.toVariantMap());
        m_networkError=accepted?QString():m_policyError;emit optionsChanged();return accepted;
    }
    if(!networkEditAllowed())return false;
    const QStringList types={"DOMAIN","DOMAIN-SUFFIX","DOMAIN-KEYWORD","IP-CIDR","IP-CIDR6","PROCESS-NAME","DST-PORT","SRC-IP-CIDR","MATCH"};
    bool valid=types.contains(type)&&pattern.size()<=2048&&!pattern.contains(QRegularExpression("[,\\r\\n]"));
    QStringList policies={"DIRECT","REJECT","SWIRL"};for(const auto &g:m_options.customGroups)policies.append(g.toMap().value("name").toString());
    for(const auto &node:m_store.nodes())policies.append(node.id);
    valid=valid&&policies.contains(policy)&&(type=="MATCH"||!pattern.trimmed().isEmpty());
    if(type=="IP-CIDR"||type=="IP-CIDR6"||type=="SRC-IP-CIDR") {
        const auto cidr=QHostAddress::parseSubnet(pattern);valid=valid&&!cidr.first.isNull()&&cidr.second>=0;
    }
    if(type=="DST-PORT"){bool ok=false;const auto port=pattern.toInt(&ok);valid=valid&&ok&&port>0&&port<=65535;}
    if(!valid||index<-1||index>=m_options.customRules.size()||(index<0&&m_options.customRules.size()>=1000)){m_networkError=QStringLiteral("规则类型、匹配值或目标策略无效。");emit optionsChanged();return false;}
    auto rules=m_options.customRules;
    auto rule=type=="MATCH"?"MATCH,"+policy:type+","+pattern.trimmed()+","+policy;
    if(index>=0) {
        const auto previous=routingRuleFields(rules[index]);
        const auto options=previous.mid(routingRuleTargetIndex(previous)+1);
        // The current editor has no modifier controls. Preserve hidden options
        // on the same rule kind (or the equivalent IPv4/IPv6 CIDR kind), and
        // reject a type change that would otherwise discard their semantics.
        if(!options.isEmpty()) {
            if(previous.value(0)!=type&&!(destinationCidrRule(previous.value(0))&&destinationCidrRule(type))) {
                m_networkError=QStringLiteral("原规则含当前编辑器未显示的附加参数，不能通过更改类型丢弃；原规则保持不变。");emit optionsChanged();return false;
            }
            rule+=','+options.join(',');
        }
        if(routingRuleFields(rule)!=previous)rules[index]=rule;
    } else rules.append(rule);
    return commitRoutingConfiguration(rules,m_options.customGroups);
}
bool EngineController::removeRoutingRule(int index) {
    if(m_store.configurationV2()){
        auto rules=m_policyDocument.value("custom_rules").toArray();if(index<0||index>=rules.size())return false;
        rules.removeAt(index);auto document=m_policyDocument;document.insert("custom_rules",rules);
        const bool accepted=applyPolicyDocument(document.toVariantMap());m_networkError=accepted?QString():m_policyError;emit optionsChanged();return accepted;
    }
    if(!networkEditAllowed()||index<0||index>=m_options.customRules.size())return false;
    auto rules=m_options.customRules;rules.removeAt(index);
    return commitRoutingConfiguration(rules,m_options.customGroups);
}
bool EngineController::savePolicyGroup(const QString &name,const QString &type,const QStringList &members) {
    if(!networkEditAllowed())return false;
    if(name.trimmed().isEmpty()||name!=name.trimmed()||name.contains(QRegularExpression("[,\\x00-\\x1f\\x7f]"))||name.size()>100||QStringList{"DIRECT","REJECT","SWIRL","GLOBAL"}.contains(name)||
       !QStringList{"select","url-test","fallback","load-balance"}.contains(type)||members.isEmpty()) {
        m_networkError=QStringLiteral("策略组名称、类型或子策略无效。");emit optionsChanged();return false;
    }
    auto groups=m_options.customGroups;
    int position=-1;for(int i=0;i<groups.size();++i)if(groups[i].toMap().value("name")==name.trimmed())position=i;
    QVariantMap group{{"name",name.trimmed()},{"type",type},{"proxies",members},{"url","https://www.gstatic.com/generate_204"},{"interval",300}};
    // The existing editor edits name/type/members only; keep stored options it
    // cannot display, and reject incompatible combinations instead of erasing.
    if(position>=0){group=groups[position].toMap();group["type"]=type;group["proxies"]=members;}
    if(position>=0)groups[position]=group;else groups.append(group);
    return commitRoutingConfiguration(m_options.customRules,groups);
}
bool EngineController::removePolicyGroup(const QString &name) {
    if(!networkEditAllowed())return false;
    for(const auto &rule:m_options.customRules) {
        const auto fields=routingRuleFields(rule);
        if(fields.value(routingRuleTargetIndex(fields))==name){m_networkError=QStringLiteral("请先删除引用此策略组的规则。");emit optionsChanged();return false;}
    }
    for(const auto &value:m_options.customGroups){const auto group=value.toMap();if(group.value("name")!=name&&group.value("proxies").toStringList().contains(name)){m_networkError=QStringLiteral("请先移除其他策略组对此组的引用。");emit optionsChanged();return false;}}
    auto groups=m_options.customGroups;
    for(int i=groups.size()-1;i>=0;--i)if(groups[i].toMap().value("name")==name)groups.removeAt(i);
    return commitRoutingConfiguration(m_options.customRules,groups);
}
QVariantList EngineController::routingRules() const {
    if(processAlive())return m_engine->routingRules();
    auto preview=m_options;preview.routingMode="rule";preview.directSession=false;
    return RustCoreEngine::routingRulesForOptions(preview);

}

bool EngineController::elevated() const {
#ifdef Q_OS_WIN
    HANDLE token=nullptr;TOKEN_ELEVATION elevation{};DWORD size=0;
    if(!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token))return false;
    const bool result=GetTokenInformation(token,TokenElevation,&elevation,sizeof(elevation),&size)&&elevation.TokenIsElevated;
    CloseHandle(token);return result;
#else
    return false;
#endif
}
bool EngineController::tunSupported() const {return RustCoreEngine::nativeTunAvailable();}
bool EngineController::setTunEnabled(bool enabled) {
    m_routingError.clear();
    if(enabled&&!tunSupported()){m_routingError=QStringLiteral("TUN 启动组件或驱动缺失，请重新安装完整测试包。");emit statusChanged();return false;}
    if(!enabled&&m_options.meteredNetwork){m_routingError=QStringLiteral("计费网络模式正在使用增强模式，请先关闭计费网络模式。");emit statusChanged();return false;}
    if(m_systemProxy.busy()||busy()||nodeBusy()||routingBusy()||m_store.saving()){
        m_routingError=QStringLiteral("正在处理网络配置，请稍后切换 TUN。");emit statusChanged();return false;
    }
    if(enabled&&!m_store.configurationV2()){m_routingError=QStringLiteral("请先在策略页确认并保存出口配置。");emit statusChanged();return false;}
    if(m_store.configurationV2()){
        return beginTunTransition(enabled);
    }
    const bool previous=m_options.tunEnabled;m_options.tunEnabled=enabled;
    if(!saveNetworkConfiguration()){m_options.tunEnabled=previous;return false;}
    emit statusChanged();return true;
}
bool EngineController::beginTunTransition(bool enabled){
        if(m_engine->status().tunRecoveryRequired){m_routingError=QStringLiteral("上次 TUN 恢复尚未确认，请先使用“恢复网络”完成恢复。");emit statusChanged();return false;}
        auto candidate=m_options;candidate.nodes=availableNodes();candidate.tunEnabled=enabled;
        if(enabled==m_options.tunEnabled&&((processAlive()&&tunEnabled()==enabled)||(!processAlive()&&!enabled)))return true;
        QJsonObject runtime;const auto error=RustCoreEngine::configurationV2(candidate,m_policyDocument,&runtime);
        if(!error.isEmpty()){m_routingError=error;emit statusChanged();return false;}
        if(enabled&&m_policyDocument.value("mode")!=QJsonValue("direct")){
            QSet<QString> missingTargets;
            for(const auto &entry:m_policyDocument.value("missing_targets").toArray()){
                const auto item=entry.toObject();
                missingTargets.insert(item.value("kind").toString()+":"+item.value("id").toString());
            }
            const auto groups=m_policyDocument.value("groups").toArray();
            const std::function<bool(const QJsonObject &,int,QSet<QString> &)> startable=[&](const QJsonObject &target,int depth,QSet<QString> &visited)->bool{
                if(depth>16)return false;
                const auto kind=target.value("kind").toString(),id=target.value("id").toString();
                if(missingTargets.contains(kind+":"+id))return false;
                if(kind=="node")return !id.isEmpty();
                if(kind!="group"||id.isEmpty()||visited.contains(id))return false;
                visited.insert(id);
                for(const auto &entry:groups){
                    const auto group=entry.toObject();if(group.value("id").toString()!=id)continue;
                    if(group.value("strategy")==QJsonValue("manual"))return group.value("selected").isObject()&&startable(group.value("selected").toObject(),depth+1,visited);
                    for(const auto &member:group.value("members").toArray())if(member.isObject()){auto branch=visited;if(startable(member.toObject(),depth+1,branch))return true;}
                    return false;
                }
                return false;
            };
            QSet<QString> visited;
            if(!startable(m_policyDocument.value("default_policy").toObject().value("target").toObject(),0,visited)){
                m_routingError=QStringLiteral("默认策略尚未选择有效出口；请先在「策略」页选择默认出口后再开启 TUN。");
                emit statusChanged();return false;
            }
        }
        TunTransition transition;transition.previous=m_options;transition.target=enabled;
        transition.wasRunning=processAlive();transition.proxyIntent=m_proxyRequested||m_systemProxy.owned();
        m_tunTransition=std::move(transition);
        m_proxyRequested=false;cancelSystemProxyCheck();m_tests.cancel();
        if(m_lanSession)m_lanSession->stop();
        m_systemProxy.disable();
        QTimer::singleShot(0,this,&EngineController::advanceTunTransition);emit statusChanged();return true;
}

void EngineController::advanceTunTransition(){
    if(!m_tunTransition||m_shuttingDown)return;
    auto &transition=*m_tunTransition;
    if(transition.phase==TunPhase::ReleasingProxy){
        if(m_systemProxy.busy())return;
        if(m_systemProxy.owned()){
            m_proxyRequested=transition.proxyIntent;
            finishTunTransition(QStringLiteral("系统代理恢复失败，保留原内核运行：")+m_systemProxy.error());return;
        }
        transition.phase=TunPhase::StoppingCore;
        if(m_engine->status().state!=ProxyEngine::State::Stopped){m_engine->stop();return;}
    }
    const auto status=m_engine->status();
    if(transition.phase==TunPhase::StoppingCore){
        if(status.tunRecoveryRequired){finishTunTransition(QStringLiteral("TUN 网络恢复尚未完成，已停止切换：")+status.message);return;}
        if(status.state==ProxyEngine::State::Degraded||status.state==ProxyEngine::State::Failed){
            finishTunTransition(QStringLiteral("内核停止未确认，已停止切换；请重试停止以完成恢复：")+status.message);return;
        }
        if(status.processAlive||status.state!=ProxyEngine::State::Stopped)return;
        if(transition.cancelled&&!transition.saved){finishTunTransition();return;}
        if(transition.cancelled)transition.rollback=true;
        if(transition.rollback&&!transition.saved){
            transition.phase=TunPhase::Starting;
            if(transition.wasRunning&&!transition.cancelled)startConfiguredSession();
            else {finishTunTransition(transition.error);return;}
        }else{
            auto candidate=transition.rollback?transition.previous:m_options;
            candidate.nodes=availableNodes();candidate.tunEnabled=transition.rollback?transition.previous.tunEnabled:transition.target;
            transition.phase=TunPhase::Saving;
            if(!applyPolicyConfiguration(m_policyDocument,candidate,true))tunPolicyCompleted(false,m_policyError);
            return;
        }
    }
    if(!m_tunTransition||transition.phase!=TunPhase::Starting)return;
    const auto current=m_engine->status();
    const bool desired=transition.rollback?transition.previous.tunEnabled:transition.target;
    if(current.state==ProxyEngine::State::Running&&current.apiHealthy&&current.tunEnabled==desired){
        const bool proxy=transition.proxyIntent&&!transition.cancelled;
        const auto error=transition.error+(transition.rollback?QStringLiteral("；已恢复原模式。"):QString());finishTunTransition(error);
        if(proxy){m_proxyRequested=true;QTimer::singleShot(0,this,[this,error]{if(m_proxyRequested&&!m_shuttingDown){setSystemProxy(true);if(!error.isEmpty()){m_routingError=error;emit statusChanged();}}});}
    }else if(current.state==ProxyEngine::State::Failed||current.state==ProxyEngine::State::Degraded||(current.state==ProxyEngine::State::Stopped&&!m_startAfterProbes)||(current.state==ProxyEngine::State::Running&&current.apiHealthy&&current.tunEnabled!=desired)){
        if(transition.rollback){finishTunTransition(transition.error+QStringLiteral("；原模式重新启动失败：")+current.message);return;}
        transition.error=QStringLiteral("TUN 切换未完成：")+current.message;
        transition.rollback=true;transition.phase=TunPhase::StoppingCore;m_engine->stop();
        QTimer::singleShot(0,this,&EngineController::advanceTunTransition);
    }
}
void EngineController::tunPolicyCompleted(bool success,const QString &error){
    if(!m_tunTransition||m_tunTransition->phase!=TunPhase::Saving)return;
    auto &transition=*m_tunTransition;
    if(!success){
        if(transition.rollback){finishTunTransition(transition.error+QStringLiteral("；恢复配置失败：")+error);return;}
        transition.error=QStringLiteral("TUN 配置未保存，保留原设置：")+error;
        transition.rollback=true;transition.phase=TunPhase::StoppingCore;
        QTimer::singleShot(0,this,&EngineController::advanceTunTransition);return;
    }
    transition.saved=!transition.rollback;
    if(transition.cancelled&&transition.saved){transition.rollback=true;transition.phase=TunPhase::StoppingCore;QTimer::singleShot(0,this,&EngineController::advanceTunTransition);return;}
    if(transition.cancelled||(!transition.wasRunning&&(!transition.target||transition.rollback))){finishTunTransition(transition.error);return;}
    transition.phase=TunPhase::Starting;startConfiguredSession();
    QTimer::singleShot(0,this,&EngineController::advanceTunTransition);
}
void EngineController::finishTunTransition(const QString &error){
    const bool recovery=m_tunTransition&&m_tunTransition->recovery;
    const auto message=error;m_tunTransition.reset();m_routingError=message;
    emit optionsChanged();emit statusChanged();
    if(recovery)emit tunRecoveryFinished(message.isEmpty(),message.isEmpty()?QStringLiteral("Swirl 的网络设置已恢复，TUN 已关闭，可以重新开启系统代理。"):message);
}
bool EngineController::recoverTunNetwork(){
    if(m_shuttingDown||busy()||m_policyBusy||processAlive()||m_systemProxy.owned()||m_systemProxy.busy()){
        m_routingError=QStringLiteral("请等待当前 Swirl 会话停止，再恢复网络。");emit statusChanged();return false;
    }
    if(!tunRecoveryRequired())return false;
    m_tunRecovering=true;m_routingError.clear();emit statusChanged();
    m_engine->recoverTunNetwork();return true;
}

void EngineController::setCaptureProxyPort(int port) {
    if(port<0||port>65535||port==m_captureProxyPort)return;
    m_captureProxyPort=port;
    if(m_systemProxy.owned()||m_proxyChecking||m_systemProxy.busy()){
        cancelSystemProxyCheck();m_systemProxy.disable();if(m_proxyRequested)setSystemProxy(true);
    }
}

QStringList EngineController::lanAddresses() const {
    return m_lanAddresses;
}
void EngineController::refreshLanAddresses(){
    // GetAdaptersAddresses was running inside a QML text binding on every
    // status tick, including while its LAN dialog was closed (profiled ~9ms).
    if(m_lanScanPending||m_shuttingDown)return;m_lanScanPending=true;
    using Scan=QPair<QList<QNetworkInterface>,QByteArray>;
    auto promise=std::make_shared<QPromise<Scan>>();
    auto *watcher=new QFutureWatcher<Scan>(this);
    connect(watcher,&QFutureWatcher<Scan>::finished,this,[this,watcher]{
        const auto scan=watcher->result();m_interfaces=scan.first;watcher->deleteLater();m_lanScanPending=false;
        if(!scan.second.isEmpty()){
            if(!m_networkIdentity.isEmpty()&&m_networkIdentity!=scan.second)m_tests.invalidateResults();
            m_networkIdentity=scan.second;
        }
        QStringList addresses;for(const auto &iface:m_interfaces)for(const auto &entry:iface.addressEntries()){const auto address=entry.ip();if(address.protocol()==QAbstractSocket::IPv4Protocol&&!address.isLoopback()&&!address.isNull())addresses.append(address.toString());}
        m_lanAddresses=addresses;emit lanAddressesChanged();
        emit interfacesChanged();
    });
    watcher->setFuture(promise->future());
    QThreadPool::globalInstance()->start([promise]{
        promise->start();const auto interfaces=QNetworkInterface::allInterfaces();promise->addResult(Scan{interfaces,networkIdentity(interfaces)});promise->finish();
    });
}
bool EngineController::lanSupported() const {
#ifdef Q_OS_WIN
    return RustCoreLibrary::instance().supportsLanProxy();
#else
    return false;
#endif
}
QVariantMap EngineController::lanConfiguration() const {
    if(!m_options.lanConfiguration.isEmpty()){auto value=m_options.lanConfiguration;for(const auto &key:{"auth","username","password","host_addresses"})value.remove(QLatin1String(key));return value;}
    return {{"listen_ip",""},{"http_port",7899},{"socks_port",7899},{"udp_port_start",7900},{"udp_port_end",7915},
        {"allowed_cidrs",QStringList{}},{"max_connections",128},{"max_connections_per_client",16},{"auth_failures_per_minute",10},{"idle_timeout_secs",300}};
}
QVariantMap EngineController::lanStatus() const {
    auto status=m_engine->status().lan.toVariantMap();
    status.insert("status_confirmed",processAlive()&&apiHealthy()&&m_engine->status().lan.value("health_error").toString().isEmpty());
    status.insert("phase",m_lanSession?m_lanSession->phase():QStringLiteral("idle"));
    status.insert("firewall_recovery_needed",lanRecoveryNeeded());
    status.insert("error",m_lanSession?m_lanSession->error():QString());
    return status;
}
QVariantList EngineController::lanInterfaces() const {
    QVariantList rows;
    for(const auto &iface:m_interfaces){
        if(!iface.flags().testFlag(QNetworkInterface::IsUp)||iface.flags().testFlag(QNetworkInterface::IsLoopBack))continue;
        for(const auto &entry:iface.addressEntries()){
            const auto ip=entry.ip().toString();if(!LanFirewall::privateIpv4(ip)||entry.prefixLength()<1)continue;
            const auto subnet=QHostAddress::parseSubnet(ip+'/'+QString::number(entry.prefixLength()));
            rows.append(QVariantMap{{"index",iface.index()},{"ip",ip},{"prefix",entry.prefixLength()},
                {"cidr",subnet.first.toString()+'/'+QString::number(subnet.second)},{"name",iface.humanReadableName()},
                {"label",iface.humanReadableName()+" · "+ip}});
        }
    }
    return rows;
}
bool EngineController::configureLan(const QString &username,const QString &password) {
    auto configuration=lanConfiguration();configuration.insert("username",username);configuration.insert("password",password);
    return configureLanAccess(configuration);
}
bool EngineController::configureLanAccess(const QVariantMap &input) {
    if(lanBusy()||lanEnabled()||m_policyBusy||m_imports.busy()){
        m_networkError=QStringLiteral("请先停止局域网代理，并等待配置事务结束；现有本机连接保持运行。");emit optionsChanged();return false;
    }
    auto values=QJsonObject::fromVariantMap(input);
    const auto username=values.take("username").toString();
    const auto provided=values.take("password").toString();
    const auto password=provided.isEmpty()?m_options.lanPassword:provided;
    values.insert("auth",QJsonObject{{"username",username},{"password",password}});
    values.remove("host_addresses"); // The native preflight supplies fresh OS identities.
    QJsonObject canonical;
    if(!LanFirewall::validateConfiguration(values,&canonical,&m_networkError)){emit optionsChanged();return false;}
    bool assigned=false;
    for(const auto &entry:lanInterfaces())if(entry.toMap().value("ip").toString()==canonical.value("listen_ip").toString())assigned=true;
    if(!assigned){m_networkError=QStringLiteral("请选择当前存在且已启用的局域网 IPv4 接口。");emit optionsChanged();return false;}
    canonical.remove("auth");
    if(m_store.configurationV2()){
        // Use the existing durable V2 transaction for preferences as well.
        // The runtime plan is identical and established flows stay alive; no
        // direct NodeStore write bypasses its receipt/recovery barrier.
        auto candidate=m_options;candidate.lanConfiguration=canonical.toVariantMap();
        candidate.lanUsername=username;candidate.lanPassword=password;candidate.allowLan=false;
        const bool accepted=applyPolicyConfiguration(m_policyDocument,candidate);
        m_networkError=accepted?QString():m_policyError;emit optionsChanged();return accepted;
    }
    const auto previous=m_options.lanConfiguration;const auto oldUser=m_options.lanUsername,oldPassword=m_options.lanPassword;
    m_options.lanConfiguration=canonical.toVariantMap();m_options.lanUsername=username;m_options.lanPassword=password;
    m_options.allowLan=false;m_networkError.clear();
    if(saveNetworkConfiguration()){emit statusChanged();return true;}
    m_options.lanConfiguration=previous;m_options.lanUsername=oldUser;m_options.lanPassword=oldPassword;emit optionsChanged();return false;
}
bool EngineController::setLanEnabled(bool enabled) {
    m_networkError.clear();
    if(!enabled)return m_lanSession->stop();
    if(!lanSupported()){m_networkError=QStringLiteral("当前构建或平台未提供原生局域网代理安全集成；未开启监听。");emit optionsChanged();return false;}
    if(!elevated()){m_networkError=QStringLiteral("局域网代理需要管理员权限，以创建和恢复精确的 Windows 防火墙规则。");emit optionsChanged();return false;}
    if(!m_store.configurationV2()){m_networkError=QStringLiteral("请先完成现有策略迁移，再启用局域网代理；未改变已有连接。");emit optionsChanged();return false;}
    if(!lanConfigured()){m_networkError=QStringLiteral("请先配置局域网接口、端口、允许的客户端 CIDR 和认证。");emit optionsChanged();return false;}
    if(m_policyBusy||routingBusy()||busy()||m_imports.busy()){
        m_networkError=QStringLiteral("请等待当前内核或配置操作完成后，再启用局域网代理。");emit optionsChanged();return false;
    }
    const bool startCore=!processAlive();
    if(startCore&&!canStart()){m_networkError=QStringLiteral("Rust Core 当前无法启动，未开启局域网代理。");emit optionsChanged();return false;}
    auto configuration=QJsonObject::fromVariantMap(m_options.lanConfiguration);
    configuration.insert("auth",QJsonObject{{"username",m_options.lanUsername},{"password",m_options.lanPassword}});
    if(!m_lanSession->start(configuration)){m_networkError=m_lanSession->error();emit optionsChanged();return false;}
    // This starts only the existing policy runtime. It never requests WinINET
    // ownership, enables TUN, or changes the user's selected outbound.
    if(startCore){startConfiguredSession();if(!processAlive()&&!busy()){
        m_lanSession->stop();m_networkError=!m_policyError.isEmpty()?m_policyError:!m_nodeError.isEmpty()?m_nodeError:QStringLiteral("Rust Core 无法启动，未开启局域网代理。");emit optionsChanged();return false;
    }}
    emit statusChanged();return true;
}
bool EngineController::recoverLan(){
    if(!elevated()){m_networkError=QStringLiteral("恢复 LAN 防火墙规则需要管理员权限。");emit optionsChanged();return false;}
    return m_lanSession->recover();
}

bool EngineController::setGatewayForwarding(bool enabled) {
    if(enabled){m_routingError=QStringLiteral("本测试版尚未接入 TUN 网关启动与恢复组件，暂无法开启。网关配置保持不变。");emit statusChanged();return false;}
    if(enabled&&m_options.meteredNetwork){m_routingError=QStringLiteral("请先关闭计费网络模式，再开启局域网网关。");emit statusChanged();return false;}
    if(enabled){if(m_options.gatewayForwarding)return true;m_tunBeforeGateway=m_options.tunEnabled;m_options.gatewayForwarding=true;
        if(setTunEnabled(true))return true;m_options.gatewayForwarding=false;return false;}
    if(!m_options.gatewayForwarding)return true;m_options.gatewayForwarding=false;m_options.tunEnabled=m_tunBeforeGateway;saveNetworkConfiguration();
    if(m_connectionRequested&&!m_store.selectedId().isEmpty()&&(processAlive()||busy())){cancelSystemProxyCheck();m_systemProxy.disable();m_restartPending=true;m_engine->stop();}
    emit statusChanged();return true;
}

bool EngineController::configureMeteredAllowlist(const QStringList &processes) {
    if(busy()||nodeBusy()||routingBusy()){m_networkError=QStringLiteral("请等待网络操作结束。");emit optionsChanged();return false;}
    QStringList valid;
    for(const auto &value:processes){const auto name=value.trimmed();if(!QRegularExpression("^[A-Za-z0-9_. -]{1,128}\\.exe$").match(name).hasMatch()||valid.size()>=64){m_networkError=QStringLiteral("允许名单最多 64 项，每项填写 Windows 程序名，例如 chrome.exe。");emit optionsChanged();return false;}if(!valid.contains(name,Qt::CaseInsensitive))valid.append(name);}
    const auto previous=m_options.meteredAllowlist;m_options.meteredAllowlist=valid;
    if(!saveNetworkConfiguration()){m_options.meteredAllowlist=previous;return false;}
    if(m_options.meteredNetwork&&processAlive())startConfiguredSession();return true;
}
bool EngineController::setMeteredEnabled(bool enabled) {
    m_routingError.clear();
    if(enabled){m_routingError=QStringLiteral("Rust Core 暂不支持计费网络接管；允许名单和已有配置保持不变。");emit statusChanged();return false;}
    if(enabled==m_options.meteredNetwork)return true;
    if(busy()||nodeBusy()||routingBusy()||m_options.gatewayForwarding){m_routingError=QStringLiteral("请先停止网关并等待当前网络操作结束。");emit statusChanged();return false;}
    if(enabled&&!elevated()){m_routingError=QStringLiteral("计费网络模式需要管理员权限，以通过 TUN 接管程序网络。");emit statusChanged();return false;}
    const auto oldTun=m_options.tunEnabled;const auto oldMode=m_options.routingMode;
    if(enabled){m_tunBeforeMetered=oldTun;m_modeBeforeMetered=oldMode;m_options.tunEnabled=true;m_options.routingMode="rule";}
    else {m_options.tunEnabled=m_tunBeforeMetered;m_options.routingMode=m_modeBeforeMetered;}
    m_options.meteredNetwork=enabled;
    if(!saveNetworkConfiguration()){m_options.meteredNetwork=!enabled;m_options.tunEnabled=oldTun;m_options.routingMode=oldMode;return false;}
    m_meteredPending=enabled;m_meteredOldTun=oldTun;m_meteredOldMode=oldMode;
    if(enabled||processAlive())startConfiguredSession();emit statusChanged();return true;
}

namespace {
QJsonObject emptyPolicyDocument(const QString &mode,const QString &selected) {
    const auto target=selected.isEmpty()?QJsonObject{{"kind","unconfigured"}}:QJsonObject{{"kind","node"},{"id",selected}};
    return {{"schema",2},{"mode",mode},{"default_policy",QJsonObject{{"id","policy:default"},{"target",target}}},
        {"service_policies",QJsonArray{}},{"groups",QJsonArray{}},{"explicit_direct_rules",QJsonArray{}},
        {"custom_rules",QJsonArray{}},{"missing_targets",QJsonArray{}}};
}
QJsonObject durableReceipt(const QJsonObject &input) {
    return {{"store_id",input.value("store_id")},{"request_id",input.value("request_id")},
        {"saved_revision",input.value("saved_revision")},{"plan_digest",input.value("plan_digest")}};
}
QJsonObject legacyMatcher(const QString &type,const QString &pattern,bool resolve) {
    if(type=="DOMAIN"||type=="DOMAIN-SUFFIX"||type=="DOMAIN-KEYWORD")
        return {{"type",type=="DOMAIN"?"domain":type=="DOMAIN-SUFFIX"?"domain_suffix":"domain_keyword"},{"value",pattern.toLower()}};
    if(type=="IP-CIDR"||type=="IP-CIDR6")return {{"type","cidr"},{"value",pattern},{"resolve",resolve}};
    if(type=="SRC-IP-CIDR")return {{"type","source_cidr"},{"value",pattern}};
    if(type=="DST-PORT")return {{"type","destination_port"},{"value",pattern.toInt()}};
    return {};
}
QString policyFailureText(const QJsonObject &response) {
    const auto message=response.value("error").toString();
    const auto code=response.value("code").toString(message);
    return QStringLiteral("策略未完成应用（%1 / %2）；未自动改为 DIRECT。").arg(response.value("phase").toString("configuration"),code.left(128));
}
}
QString EngineController::newPolicyId() const {return QUuid::createUuid().toString(QUuid::WithoutBraces);}
QVariantList EngineController::policyGroups() const {
    if(!m_store.configurationV2())return m_options.customGroups;
    QVariantList rows;
    for(const auto &entry:m_policyDocument.value("groups").toArray()) {
        auto row=entry.toObject().toVariantMap();row.insert("type",row.value("strategy"));rows.append(row);
    }
    return rows;
}
QVariantList EngineController::policyTargetOptions() const {
    QVariantList result{{QVariantMap{{"kind","direct"},{"id",""},{"name","DIRECT"},{"available",true}}}};
    for(const auto &row:nodeCatalog()){
        const auto node=row.toMap();result.append(QVariantMap{{"kind","node"},{"id",node.value("id")},{"name",node.value("name")},
            {"sourceName",node.value("sourceName")},{"available",node.value("nativeExecutable")},{"reason",node.value("unsupportedReason")}});
    }
    for(const auto &entry:m_policyDocument.value("groups").toArray()){
        const auto group=entry.toObject();result.append(QVariantMap{{"kind","group"},{"id",group.value("id").toString()},
            {"name",group.value("name").toString()},{"available",true}});
    }
    return result;
}
void EngineController::initializePolicyConfiguration() {
    if(m_store.configurationV2()) {
        m_policyDocument=m_store.networkConfiguration().value("policyDocumentV2").toObject();
        if(m_policyDocument.value("schema").toInt()!=2||m_store.configurationRecoveryRequired()){
            m_policyError=QStringLiteral("V2 配置需要恢复，未连接或退回旧模式。");m_policyState="reconciling";
        }else{
            m_options.policyDocument=m_policyDocument;m_options.routingMode=m_policyDocument.value("mode").toString();
            m_options.configurationStoreId=m_store.configurationStoreId();m_options.configurationRevision=m_store.configurationRevision();
            const auto receipt=m_store.configurationReceipt();m_options.configurationDigest=receipt.value("plan_digest").toString();
            m_options.configurationRequestId=receipt.value("request_id").toString();m_policyReceipt=receipt;
        }
    }else{
        m_policyDocument=emptyPolicyDocument(m_options.routingMode,m_store.selectedId());
        const bool existing=!m_store.nodes().isEmpty()||!m_options.customGroups.isEmpty()||!m_options.customRules.isEmpty()||!m_store.networkConfiguration().isEmpty();
        m_policyMigrationRequired=existing;
        m_policyMigrationSummary=QStringLiteral("确认后将旧出口、规则和策略组转换为稳定 ID，并采用本地直连、专属服务、中国规则、其他规则、默认策略的顺序。原文件在验证或保存失败时保持不变。");
        QHash<QString,QString> groups;QSet<QString> nodeIds,nodeNames;
        for(const auto &node:m_store.nodes()){nodeIds.insert(node.id);nodeNames.insert(node.name);}
        bool valid=RustCoreEngine::validatePolicyGroups(m_store.nodes(),m_options.customGroups).isEmpty();
        for(const auto &entry:m_options.customGroups){
            const auto group=entry.toMap();const auto name=group.value("name").toString();
            if(name.isEmpty()||groups.contains(name)||nodeIds.contains(name)||nodeNames.contains(name)||QStringList{"DIRECT","REJECT","SWIRL","GLOBAL"}.contains(name)){valid=false;break;}
            groups.insert(name,newPolicyId());
        }
        const auto targetFor=[&](const QString &value)->QJsonObject {
            if(value=="DIRECT")return {{"kind","direct"}};
            if(value=="REJECT")return {{"kind","reject"}};
            if(value=="SWIRL")return m_policyDocument.value("default_policy").toObject().value("target").toObject();
            if(nodeIds.contains(value))return {{"kind","node"},{"id",value}};
            if(groups.contains(value))return {{"kind","group"},{"id",groups.value(value)}};
            valid=false;return {};
        };
        QJsonArray convertedGroups;
        if(valid)for(const auto &entry:m_options.customGroups){
            const auto old=entry.toMap();const auto type=old.value("type").toString();
            const auto strategy=type=="select"?"manual":type=="url-test"?"url_test":type=="fallback"?"fallback":type=="load-balance"?"load_balance":"";
            if(QString::fromLatin1(strategy).isEmpty()){valid=false;break;}
            QJsonArray members;for(const auto &member:old.value("proxies").toStringList())members.append(targetFor(member));
            QJsonObject group{{"id",groups.value(old.value("name").toString())},{"name",old.value("name").toString()},{"strategy",strategy},{"members",members}};
            if(type=="select")group.insert("selected",targetFor(old.value("default-selected",old.value("proxies").toStringList().value(0)).toString()));
            else group.insert("probe",QJsonObject{{"url",old.value("url").toString()},{"interval_ms",old.value("interval",300).toInt()*1000},
                {"timeout_ms",old.value("timeout",5000).toInt()},{"expected_status",old.value("expected-status",204).toInt()},
                {"tolerance_ms",old.value("tolerance",0).toInt()},{"success_threshold",1},{"failure_threshold",2},{"switch_cooldown_ms",30000}});
            convertedGroups.append(group);
        }
        QJsonArray rules;
        if(valid)for(int i=0;i<m_options.customRules.size();++i){
            const auto fields=routingRuleFields(m_options.customRules[i]);const auto type=fields.value(0),value=fields.value(1);
            const bool cidr=type=="IP-CIDR"||type=="IP-CIDR6";
            if(fields.size()!=(type=="MATCH"?2:3)&&!(cidr&&fields.size()==4&&fields.last()=="no-resolve")){valid=false;break;}
            const auto target=targetFor(fields.value(routingRuleTargetIndex(fields)));
            if(type=="MATCH"){
                if(i!=m_options.customRules.size()-1){valid=false;break;}
                if(target.value("kind")==QJsonValue("node")||target.value("kind")==QJsonValue("group")){
                    auto entity=m_policyDocument.value("default_policy").toObject();entity.insert("target",target);m_policyDocument.insert("default_policy",entity);
                }else rules.append(QJsonObject{{"id",newPolicyId()},{"name",QStringLiteral("迁移的终结规则")},{"enabled",true},{"priority",i+1},{"matcher",QJsonObject{{"type","match"}}},{"target",target}});
                continue;
            }
            const auto matcher=legacyMatcher(type,value,!fields.contains("no-resolve"));
            if(matcher.isEmpty()){valid=false;break;}
            rules.append(QJsonObject{{"id",newPolicyId()},{"name",QStringLiteral("迁移规则 %1").arg(i+1)},
                {"enabled",true},{"priority",i+1},{"matcher",matcher},{"target",target}});
        }
        if(valid){m_policyDocument.insert("groups",convertedGroups);m_policyDocument.insert("custom_rules",rules);}
        else {m_policyMigrationError=QStringLiteral("旧配置存在名称歧义、无法解析的引用或未支持的规则；未部分迁移，也未覆盖原文件。");m_policyError=m_policyMigrationError;}
    }
    if(m_smartRoutingEligible)m_options.rulesDirectory=QCoreApplication::applicationDirPath()+"/rules";
    connect(m_engine.get(),&ProxyEngine::statusChanged,this,[this]{
        const auto receipt=m_engine->status().configurationReceipt;
        if(receipt!=m_policyObservedReceipt){m_policyObservedReceipt=receipt;emit policyChanged();}
        if(m_policyWaitingForStop&&!processAlive()&&m_engine->status().state==ProxyEngine::State::Stopped)continuePolicyRecoveryAfterStop();
    });
    connect(&m_tests,&NodeTestService::changed,this,[this]{
        if(m_policyWaitingForProbes&&!m_tests.busy()){m_policyWaitingForProbes=false;finishPolicyMutation(true);}
    });
    connect(&m_store,&NodeStore::changed,this,[this]{
        if(m_subscriptionReview){m_subscriptionReview.reset();m_imports.invalidateConfigurationReview(QStringLiteral("保存版本或来源已经变化；旧审阅已失效，请重新审阅。"));}
        emit policyChanged();
    });
}
QVariantMap EngineController::reviewSubscriptionConfiguration(const QString &sourceId) {
    m_subscriptionReview.reset();
    QVariantMap summary{{"sourceId",sourceId},{"canApply",false},{"pending",false},{"applied",false}};
    const auto reject=[&](const QString &error){summary.insert("error",error);return summary;};
    if(m_shuttingDown||m_policyBusy||busy()||m_store.saving()||!m_store.configurationAvailable())
        return reject(QStringLiteral("配置正在修改或需要恢复；请稍后重新审阅。"));
    if(!m_store.configurationV2())return reject(QStringLiteral("请先在策略页确认 V2 配置迁移，再审阅完整来源配置。"));
    std::optional<NodeSubscription> source;
    for(const auto &entry:m_store.subscriptions())if(entry.id==sourceId){source=entry;break;}
    if(!source)return reject(QStringLiteral("此订阅已不存在；未读取或下载旧来源。"));
    summary.insert("sourceName",source->name);
    const auto archive=m_store.networkConfiguration().value("subscriptionImportResults").toObject().value(sourceId).toObject();
    const auto configuration=archive.value("preservedConfiguration").toObject();const auto format=archive.value("configurationFormat").toString();
    summary.insert("format",QStringList{"clash","sing-box","ini"}.contains(format)?format:QString());
    if(configuration.isEmpty())return reject(QStringLiteral("此来源尚无可审阅的完整配置；节点更新不会覆盖策略。"));
    const auto sourceBytesDigest=archive.value("sourceDigest").toString();
    if(!QRegularExpression("^[0-9a-f]{64}$").match(sourceBytesDigest).hasMatch())
        return reject(QStringLiteral("旧缓存未记录原始响应身份，不能签发本次确认。请由你手动更新此订阅后重新审阅。"));
    QVariantMap projected;QString error;
    if(!projectSubscriptionProfile(configuration,format,&projected,&error))return reject(error);
    projected.remove("importMetadata");
    // Names resolve only inside this source. A display rename never grants a
    // profile access to a different subscription's nodes or existing groups.
    QHash<QString,QString> aliases,groupIds;QSet<QString> ambiguous;
    for(const auto &node:m_store.nodes())if(node.sourceId==sourceId){
        const auto alias=node.providerAlias.isEmpty()?node.name:node.providerAlias;
        if(aliases.contains(alias)&&aliases.value(alias)!=node.id)ambiguous.insert(alias);else aliases.insert(alias,node.id);
    }
    if(aliases.isEmpty()||!ambiguous.isEmpty())return reject(QStringLiteral("来源节点为空或原始名称有歧义；未猜测完整配置引用。"));
    for(const auto &reserved:QStringList{"DIRECT","REJECT","SWIRL","GLOBAL"})if(aliases.contains(reserved))
        return reject(QStringLiteral("来源节点名与保留出口名称冲突；未应用配置。"));
    const auto importedGroups=projected.value("groups").toList();
    for(const auto &entry:importedGroups){const auto name=entry.toMap().value("name").toString();
        if(name.isEmpty()||groupIds.contains(name)||aliases.contains(name)||QStringList{"DIRECT","REJECT","SWIRL","GLOBAL"}.contains(name))
            return reject(QStringLiteral("来源策略组名称重复或与节点/保留名称冲突；未猜测引用。"));
        groupIds.insert(name,newPolicyId());
    }
    bool valid=true;
    const auto targetFor=[&](const QString &name)->QJsonObject{
        if(name=="DIRECT")return {{"kind","direct"}};
        if(name=="REJECT")return {{"kind","reject"}};
        if(aliases.contains(name))return {{"kind","node"},{"id",aliases.value(name)}};
        if(groupIds.contains(name))return {{"kind","group"},{"id",groupIds.value(name)}};
        valid=false;return {};
    };
    QVariantList mappedGroups;
    for(const auto &entry:importedGroups){auto group=entry.toMap();QStringList members;
        for(const auto &member:group.value("proxies").toStringList()){targetFor(member);members.append(aliases.value(member,member));}
        group.insert("proxies",members);
        if(group.contains("default-selected")){const auto selected=group.value("default-selected").toString();targetFor(selected);group.insert("default-selected",aliases.value(selected,selected));}
        mappedGroups.append(group);
    }
    QStringList mappedRules;
    const auto importedRules=projected.value("rules").toStringList();
    for(const auto &rule:importedRules){auto parts=routingRuleFields(rule);const auto index=routingRuleTargetIndex(parts);
        const auto name=parts.value(index);targetFor(name);if(index>=parts.size()){valid=false;break;}
        parts[index]=aliases.value(name,name);mappedRules.append(parts.join(','));
    }
    if(!valid)return reject(QStringLiteral("完整配置引用了来源之外的节点或组；未按显示名猜测出口。"));
    const auto dns=projected.contains("dns")?projected.value("dns").toMap():m_options.dnsConfig;
    const auto candidateNodes=m_store.nodes();
    error=RustCoreEngine::validateNetworkConfiguration(candidateNodes,dns,mappedRules,mappedGroups);
    if(!error.isEmpty())return reject(error);
    QJsonObject document=emptyPolicyDocument(m_policyDocument.value("mode").toString(),{});QJsonArray groups,rules;
    for(const auto &entry:importedGroups){const auto old=entry.toMap();const auto name=old.value("name").toString(),type=old.value("type").toString();
        const auto strategy=type=="select"?"manual":type=="url-test"?"url_test":type=="fallback"?"fallback":type=="load-balance"?"load_balance":"";
        if(QString::fromLatin1(strategy).isEmpty())return reject(QStringLiteral("此来源策略组类型尚未映射到 V2；未改变现有策略。"));
        QJsonArray members;const auto names=old.value("proxies").toStringList();for(const auto &member:names)members.append(targetFor(member));
        QJsonObject group{{"id",groupIds.value(name)},{"name",name},{"strategy",strategy},{"members",members}};
        if(type=="select")group.insert("selected",targetFor(old.value("default-selected",names.value(0)).toString()));
        else group.insert("probe",QJsonObject{{"url",old.value("url").toString()},{"interval_ms",old.value("interval",300).toInt()*1000},
            {"timeout_ms",old.value("timeout",5000).toInt()},{"expected_status",old.value("expected-status",204).toInt()},
            {"tolerance_ms",old.value("tolerance",0).toInt()},{"success_threshold",1},{"failure_threshold",2},{"switch_cooldown_ms",30000}});
        groups.append(group);
    }
    QString defaultName;
    for(int i=0;i<importedRules.size();++i){const auto fields=routingRuleFields(importedRules[i]);const auto type=fields.value(0);
        const auto target=targetFor(fields.value(routingRuleTargetIndex(fields)));
        if(type=="MATCH"){
            if(target.value("kind")!=QJsonValue("node")&&target.value("kind")!=QJsonValue("group"))
                return reject(QStringLiteral("此完整配置的最终出口为 DIRECT/REJECT，与 V2 默认代理约束不同；未静默改变其语义。可保留节点并在策略页配置直连或拒绝规则。"));
            auto policy=document.value("default_policy").toObject();policy.insert("target",target);document.insert("default_policy",policy);defaultName=fields.value(1);continue;
        }
        const auto matcher=legacyMatcher(type,fields.value(1),!fields.contains("no-resolve"));
        if(matcher.isEmpty())return reject(QStringLiteral("完整配置含尚未映射的规则类型；原策略保持不变。"));
        rules.append(QJsonObject{{"id",newPolicyId()},{"name",QStringLiteral("来源规则 %1").arg(i+1)},{"enabled",true},{"priority",i+1},{"matcher",matcher},{"target",target}});
    }
    document.insert("groups",groups);document.insert("custom_rules",rules);
    auto options=m_options;options.nodes=candidateNodes;options.dnsConfig=dns;
    const auto validation=RustCoreEngine::validateConfigurationV2(options,document,newPolicyId());
    if(!validation.value("ok").toBool())return reject(policyFailureText(validation));
    const auto planDigest=validation.value("plan_digest").toString();
    if(!QRegularExpression("^[0-9a-f]{64}$").match(planDigest).hasMatch())return reject(QStringLiteral("内核没有返回候选配置身份；无法确认本次应用。"));
    NodeStore::ImportPlan catalog;
    if(!m_store.prepareSaveSubscription(source->id,source->name,source->url,source->intervalMinutes,source->enabled,source->formatHint,QStringLiteral("nodes-only"),&catalog,source->downloadRoute))return reject(m_store.error());
    auto network=catalog.retainedNetworkConfiguration();network.insert("policyDocumentV2",document);network.insert("dns",QJsonObject::fromVariantMap(dns));
    // This receipt is inert audit data. It is never read as future authority.
    auto outcomes=network.value("subscriptionImportResults").toObject(),outcome=outcomes.value(sourceId).toObject();
    outcome.insert("lastExplicitApplication",QJsonObject{{"schema",2},{"sourceDigest",sourceBytesDigest}});outcomes.insert(sourceId,outcome);network.insert("subscriptionImportResults",outcomes);
    if(m_reviewSession.isEmpty())m_reviewSession=newPolicyId();
    SubscriptionReviewTicket ticket;ticket.sourceId=sourceId;ticket.sourceDefinitionDigest=subscriptionDefinitionDigest(*source);
    ticket.sourceBytesDigest=sourceBytesDigest;ticket.archiveDigest=privateDigest(archive);ticket.storeId=m_store.configurationStoreId();ticket.revision=m_store.configurationRevision();
    ticket.planDigest=planDigest;ticket.session=m_reviewSession;ticket.expiry=QDeadlineTimer(600000);ticket.catalog=catalog;ticket.document=document;ticket.network=network;ticket.options=options;
    m_subscriptionReview=std::move(ticket);
    summary.insert("canApply",true);summary.insert("expiresAt",QDateTime::currentDateTime().addSecs(600).toString("HH:mm"));
    summary.insert("changes",QVariantList{
        QVariantMap{{"name",QStringLiteral("DNS")},{"before",QStringLiteral("当前 DNS 配置")},{"after",projected.contains("dns")?QStringLiteral("替换为来源 DNS（已严格校验）"):QStringLiteral("保留当前 DNS")}},
        QVariantMap{{"name",QStringLiteral("默认出口")},{"before",QStringLiteral("当前默认策略")},{"after",defaultName.left(128)}},
        QVariantMap{{"name",QStringLiteral("专属服务")},{"before",QString::number(m_policyDocument.value("service_policies").toArray().size())},{"after",QStringLiteral("0（替换现有专属服务）")}},
        QVariantMap{{"name",QStringLiteral("策略组")},{"before",QString::number(m_policyDocument.value("groups").toArray().size())},{"after",QString::number(groups.size())}},
        QVariantMap{{"name",QStringLiteral("显式直连规则")},{"before",QString::number(m_policyDocument.value("explicit_direct_rules").toArray().size())},{"after",QStringLiteral("0（替换现有显式规则）")}},
        QVariantMap{{"name",QStringLiteral("其他自定义规则")},{"before",QString::number(m_policyDocument.value("custom_rules").toArray().size())},{"after",QString::number(rules.size())}}});
    summary.insert("impact",QStringLiteral("本次替换现有服务分配、策略组和自定义规则；监听、系统代理及 TUN 不变。来源规则按原顺序放入「其他自定义」层，仍服从 Swirl 的本地直连、专属服务、中国规则、其他规则、默认策略顺序。普通已建立连接保留旧快照。确认仅对本次缓存有效，后续自动更新仍只更新节点。"));
    return summary;
}
bool EngineController::applyReviewedSubscriptionConfiguration(NodeImportService::ApplyCompletion completion,QString *error) {
    const auto reject=[&](const QString &message){if(error)*error=message;m_subscriptionReview.reset();return false;};
    if(!m_subscriptionReview)return reject(QStringLiteral("本次确认已使用或已取消；请重新审阅。"));
    auto ticket=std::move(*m_subscriptionReview);m_subscriptionReview.reset();
    if(ticket.expiry.hasExpired()||ticket.session!=m_reviewSession||ticket.storeId!=m_store.configurationStoreId()||ticket.revision!=m_store.configurationRevision())
        return reject(QStringLiteral("审阅已过期或保存版本发生变化；请重新审阅本次配置。"));
    bool sourceCurrent=false;for(const auto &source:m_store.subscriptions())if(source.id==ticket.sourceId)sourceCurrent=subscriptionDefinitionDigest(source)==ticket.sourceDefinitionDigest;
    const auto archive=m_store.networkConfiguration().value("subscriptionImportResults").toObject().value(ticket.sourceId).toObject();
    if(!sourceCurrent||archive.value("sourceDigest").toString()!=ticket.sourceBytesDigest||privateDigest(archive)!=ticket.archiveDigest)
        return reject(QStringLiteral("来源定义或缓存内容已经变化；旧确认未应用，请重新审阅。"));
    if(m_policyBusy||busy()||m_store.saving()||!m_store.configurationAvailable()||m_moduleOverlayActive)
        return reject(QStringLiteral("配置正在处理或需要恢复；本次确认已消耗，请重新审阅后再试。"));
    const auto validation=RustCoreEngine::validateConfigurationV2(ticket.options,ticket.document,newPolicyId());
    if(!validation.value("ok").toBool()||validation.value("plan_digest").toString()!=ticket.planDigest)
        return reject(QStringLiteral("内核能力或规则资源已变化；本次候选未应用，请重新审阅。"));
    m_policyCatalog=ticket.catalog;m_policyCandidateNetwork=ticket.network;m_policyCatalogCompletion=std::move(completion);m_policyReviewDigest=ticket.planDigest;
    const bool accepted=applyPolicyConfiguration(ticket.document,ticket.options);
    if(!accepted){if(error)*error=m_policyError;m_policyCatalog.reset();m_policyCatalogCompletion={};m_policyReviewDigest.clear();}
    return accepted;
}
QVariantMap EngineController::validatePolicyDocument(const QVariantMap &input) {
    auto options=m_options;options.nodes=availableNodes();
    const auto response=RustCoreEngine::validateConfigurationV2(options,QJsonObject::fromVariantMap(input),newPolicyId());
    auto result=response.toVariantMap();const auto conflicts=response.value("validation").toObject().value("conflicts");
    if(conflicts.isArray())result.insert("conflicts",conflicts.toArray().toVariantList());
    if(!response.value("ok").toBool()&&result.value("error").toString().isEmpty())result.insert("error",policyFailureText(response));
    return result;
}
bool EngineController::confirmPolicyMigration() {
    if(!m_policyMigrationRequired)return true;
    if(!m_policyMigrationError.isEmpty()){m_policyError=m_policyMigrationError;emit policyChanged();return false;}
    m_policyError.clear();m_policyMigrationConfirmed=true;return applyPolicyDocument(m_policyDocument.toVariantMap());
}
bool EngineController::applyPolicyDocument(const QVariantMap &input) {
    auto options=m_options;options.nodes=availableNodes();return applyPolicyConfiguration(QJsonObject::fromVariantMap(input),options);
}
bool EngineController::applyCatalogTransaction(const NodeStore::ImportPlan &plan,const QJsonObject &retained,
                                              NodeImportService::ApplyCompletion completion,QString *error) {
    if((!m_store.configurationV2()&&!m_policyMigrationConfirmed)||m_policyBusy||!completion){if(error)*error=QStringLiteral("目录事务不可用或已有配置修改。");return false;}
    auto network=retained.isEmpty()?m_store.networkConfiguration():retained;
    auto document=network.value("policyDocumentV2").toObject();if(document.isEmpty())document=m_policyDocument;
    QSet<QString> referenced,known;const auto removedIds=plan.removedNodeIds();const QSet<QString> removed(removedIds.cbegin(),removedIds.cend());
    const std::function<void(const QJsonValue &)> visit=[&](const QJsonValue &value){
        if(value.isArray()){for(const auto &entry:value.toArray())visit(entry);return;}
        if(!value.isObject())return;const auto object=value.toObject();
        if(object.value("kind")==QJsonValue("node"))referenced.insert(object.value("id").toString());
        for(auto it=object.begin();it!=object.end();++it)if(it.key()!="missing_targets")visit(it.value());
    };
    visit(document);for(const auto &node:plan.nodes())known.insert(node.id);
    QJsonArray tombstones;QSet<QString> missing;
    for(const auto &entry:document.value("missing_targets").toArray()){
        const auto item=entry.toObject();const auto id=item.value("id").toString();
        if(item.value("kind")!=QJsonValue("node")||(referenced.contains(id)&&!known.contains(id))){tombstones.append(item);missing.insert(id);}
    }
    for(const auto &id:referenced)if(!known.contains(id)&&removed.contains(id)&&!missing.contains(id)){
        QString label;bool sourceOwned=false;for(const auto &node:m_store.nodes())if(node.id==id){label=node.name.left(128);sourceOwned=!node.sourceId.isEmpty();break;}
        tombstones.append(QJsonObject{{"kind","node"},{"id",id},{"safe_label",label},{"reason",sourceOwned?"missing_source":"deleted_target"}});
    }
    document.insert("missing_targets",tombstones);network.insert("policyDocumentV2",document);
    auto options=m_options;options.nodes=scopedNodes(plan.nodes(),network);m_policyCatalog=plan;m_policyCatalogCompletion=std::move(completion);m_policyCandidateNetwork=network;
    const bool accepted=applyPolicyConfiguration(document,options);
    if(!accepted){if(error)*error=m_policyError;m_policyCatalog.reset();m_policyCatalogCompletion={};}
    else if(!removedIds.isEmpty())m_tests.cancel();
    return accepted;
}
bool EngineController::applyPolicyConfiguration(const QJsonObject &document,const EngineStartOptions &inputOptions,bool tunTransition) {
    const auto reject=[this](const QString &error){m_policyError=error;emit policyChanged();return false;};
    if(m_shuttingDown||m_policyBusy||(!tunTransition&&busy())||(!m_policyCatalog&&m_imports.busy())||m_store.saving())return reject(QStringLiteral("配置正在处理另一项修改，请等待完成后重试。"));
    if(m_moduleOverlayActive)return reject(QStringLiteral("请先停用配置模块，再编辑基础策略。"));
    if(m_store.configurationRecoveryRequired())return reject(QStringLiteral("配置库需要恢复，未受理新的策略修改。"));
    if(m_policyMigrationRequired&&!m_policyMigrationConfirmed)return reject(QStringLiteral("请先检查并确认旧配置迁移。"));
    if(processAlive()&&(!m_store.configurationV2()||!apiHealthy()||m_engine->status().configurationReceipt.isEmpty()))
        return reject(QStringLiteral("请先断开旧会话并完成 V2 配置迁移；未用旧接口修改运行计划。"));
    // Missing entities are durable revocation records, not permission for a
    // caller to turn any unknown UUID into an accepted unavailable target.
    const auto previousMissing=m_policyDocument.value("missing_targets").toArray();
    QSet<QString> previousGroups,nextGroups,removedNodes;
    for(const auto &entry:m_policyDocument.value("groups").toArray())previousGroups.insert(entry.toObject().value("id").toString());
    for(const auto &entry:document.value("groups").toArray())nextGroups.insert(entry.toObject().value("id").toString());
    if(m_policyCatalog){const auto removed=m_policyCatalog->removedNodeIds();removedNodes=QSet<QString>(removed.cbegin(),removed.cend());}
    for(const auto &entry:document.value("missing_targets").toArray()){
        if(previousMissing.contains(entry))continue;
        const auto missing=entry.toObject();const auto kind=missing.value("kind").toString(),id=missing.value("id").toString();
        if((kind=="node"&&removedNodes.contains(id))||(kind=="group"&&previousGroups.contains(id)&&!nextGroups.contains(id)))continue;
        return reject(QStringLiteral("缺失出口记录只能来自已保存的撤销记录或当前明确删除的节点、来源与策略组。"));
    }
    auto network=m_policyCatalog?m_policyCandidateNetwork:serializedNetworkConfiguration(&inputOptions);if(network.isEmpty())return reject(m_networkError);
    auto options=inputOptions;options.nodes=scopedNodes(options.nodes,network);
    QJsonObject candidate;const auto error=RustCoreEngine::configurationV2(options,document,&candidate);
    if(!error.isEmpty())return reject(error);
    const auto revision=m_store.issueConfigurationRevision();if(revision.isEmpty())return reject(m_store.error());
    network.insert("policyDocumentV2",document);network.insert("dns",QJsonObject::fromVariantMap(options.dnsConfig));network.insert("proxyPort",int(options.proxyPort));
    if(!m_store.reserveConfigurationLease())return reject(m_store.error());
    m_policyBusy=true;m_policyOnline=processAlive();m_policyRollingBack=false;m_stopAfterPolicy=false;m_policyRecoveryAttempts=0;m_policyIntentDurable=false;
    m_policyWaitingForProbes=false;m_policyWaitingForStop=false;m_policyRestartRecovery=false;m_policyRecoveryAction.clear();
    m_policyRequestId=newPolicyId();m_policyCandidateRevision=revision;m_policyCandidate=document;m_policyRuntimeCandidate=candidate;
    m_policyCandidateOptions=options;m_policyCandidateOptions.policyDocument=document;m_policyCandidateNetwork=network;
    m_policyRevokedNodeIds.clear();
    if(m_policyCatalog)m_policyRevokedNodeIds=m_policyCatalog->removedNodeIds();
    if(network.value("activeSubscriptionId")!=m_store.networkConfiguration().value("activeSubscriptionId")) {
        QSet<QString> allowed;for(const auto &node:options.nodes)allowed.insert(node.id);
        for(const auto &node:availableNodes())if(!allowed.contains(node.id)&&!m_policyRevokedNodeIds.contains(node.id))m_policyRevokedNodeIds.append(node.id);
    }
    m_policyBaseReceipt=m_store.configurationReceipt();m_policyPrepared=m_engine->status().configurationReceipt;m_policyPrepared.remove("prepared_token");
    m_policyError.clear();m_policyState="preparing";emit policyChanged();emit statusChanged();
    dispatchPolicyCommand(m_policyOnline?QStringLiteral("prepare_configuration_v2"):QStringLiteral("validate_configuration_v2"));
    return true;
}
QJsonObject EngineController::policyCommand(const QString &operation) const {
    QJsonObject request{{"control_schema",2},{"op",operation},{"request_id",m_policyRequestId}};
    if(operation=="validate_configuration_v2")request.insert("candidate",m_policyRuntimeCandidate);
    else if(operation=="prepare_configuration_v2"){
        request.insert("store_id",m_store.configurationStoreId());request.insert("base_saved_revision",m_store.configurationRevision());
        request.insert("candidate_revision",m_policyCandidateRevision);request.insert("expected_generation",m_policyPrepared.value("generation"));
        request.insert("base_applied_revision",m_policyPrepared.value("applied_revision"));request.insert("candidate",m_policyRuntimeCandidate);
        if(!m_policyRevokedNodeIds.isEmpty())request.insert("revoked_node_ids",QJsonArray::fromStringList(m_policyRevokedNodeIds));
    }else if(operation=="activate_configuration_v2"){
        request.insert("prepared_token",m_policyPrepared.value("prepared_token"));request.insert("plan_digest",m_policyPrepared.value("plan_digest"));
        request.insert("expected_generation",m_policyPrepared.value("expected_generation"));request.insert("candidate_revision",m_policyCandidateRevision);
    }else if(operation=="finish_configuration_v2"){
        request.insert("prepared_token",m_policyPrepared.value("prepared_token"));
        request.insert("durable_receipt",durableReceipt(m_policyRollingBack?m_policyBaseReceipt:m_store.configurationReceipt()));
    }else if(operation=="rollback_configuration_v2"){
        request.insert("prepared_token",m_policyPrepared.value("prepared_token"));request.insert("expected_generation",m_policyPrepared.value("generation"));
        request.insert("old_committed",durableReceipt(m_policyBaseReceipt));
    }
    return request;
}
void EngineController::dispatchPolicyCommand(const QString &operation) {
    m_policyOperation=operation;const auto request=policyCommand(operation);const auto requestId=m_policyRequestId;
    QMetaObject::invokeMethod(this,[this,request,requestId]{if(m_policyBusy&&m_policyRequestId==requestId)m_engine->configurationCommand(request);},Qt::QueuedConnection);
}
void EngineController::finishPolicyMutation(bool success,const QString &error) {
    if(success){
        m_policyDocument=m_policyCandidate;m_options=m_policyCandidateOptions;m_options.policyDocument=m_policyDocument;
        m_options.routingMode=m_policyDocument.value("mode").toString();m_options.directSession=m_options.routingMode=="direct";
        const auto saved=m_store.configurationReceipt();m_options.configurationStoreId=m_store.configurationStoreId();
        m_options.configurationRevision=m_store.configurationRevision();m_options.configurationDigest=saved.value("plan_digest").toString();
        m_options.configurationRequestId=saved.value("request_id").toString();m_options.selectedNodeId=m_store.selectedId();
        m_policyMigrationRequired=false;if(!m_policyOnline)m_policyReceipt=saved;
        m_policyReceipt.insert("scope",m_policyOnline?"new-requests-applied":"saved-next-connect");
    }
    const bool recoveryFailed=m_policyRestartRecovery&&!success;
    m_policyBusy=false;m_policyState=success?"idle":recoveryFailed?"reconciling":"failed";m_policyError=error;m_policyMigrationConfirmed=false;m_policyReviewDigest.clear();
    m_policyWaitingForStop=false;m_policyWaitingForProbes=false;m_policyRestartRecovery=false;m_policyRecoveryAction.clear();
    m_store.releaseConfigurationLease();
    auto catalogCompletion=std::move(m_policyCatalogCompletion);m_policyCatalogCompletion={};m_policyCatalog.reset();m_policyIntentDurable=false;
    // The store/current options own the retained catalog. Transaction working
    // copies must not outlive their result, especially after credential revoke.
    m_policyCandidateOptions={};m_policyRuntimeCandidate={};m_policyCandidateNetwork={};m_policyCandidate={};
    m_policyPrepared={};m_policyBaseReceipt={};
    m_policyRevokedNodeIds.clear();
    const auto requestId=m_policyRequestId;const bool stopAfter=m_stopAfterPolicy;
    emit policyChanged();emit optionsChanged();emit selectionChanged();emit statusChanged();
    emit policyApplyFinished(requestId,success);
    if(m_tunTransition&&m_tunTransition->phase==TunPhase::Saving)QTimer::singleShot(0,this,[this,success,error]{tunPolicyCompleted(success,error);});
    if(catalogCompletion)catalogCompletion(success,error);
    m_stopAfterPolicy=false;
    // A failed restore remains explicitly retryable; finishing a transaction
    // must not silently restart the failed release attempt or stop its listener.
    if(stopAfter&&m_stopPhase!=StopPhase::ReleaseFailed)stop();
}
void EngineController::failPolicyMutation(const QString &error) {
    m_policyError=error;
    if(m_policyIntentDurable&&m_policyCatalog&&!m_policyCatalog->removedNodeIds().isEmpty()){
        m_policyState="reconciling";m_policyError=QStringLiteral("凭据撤销尚未完成；已保留撤销意图，未恢复旧凭据。")+error;
        m_tests.cancel();m_engine->stop();emit policyChanged();return;
    }
    if(!m_policyOnline||m_policyPrepared.value("prepared_token").toString().isEmpty()) {finishPolicyMutation(false,error);return;}
    m_policyRollingBack=true;m_policyState="reconciling";emit policyChanged();dispatchPolicyCommand("rollback_configuration_v2");
}
void EngineController::abortPolicyIntent(const QString &error) {
    m_policyError=error;m_policyState="reconciling";emit policyChanged();
    m_policyDiskWrite=true;
    const auto completed=[this](bool ok,const QString &failure){
        m_policyDiskWrite=false;
        if(!ok){m_policyError=QStringLiteral("无法确认旧配置意图已清理；新请求仍保持关闭。")+failure;emit policyChanged();return;}
        dispatchPolicyCommand("finish_configuration_v2");
    };
    if(!m_store.abortConfigurationIntent(completed)){
        m_policyDiskWrite=false;
        m_policyError=QStringLiteral("无法确认配置保存结果，未释放新请求门禁。");emit policyChanged();
    }
}
void EngineController::finishPolicyDiskCommit() {
    m_policyState="committing";m_policyDiskWrite=true;emit policyChanged();
    const auto completed=[this](bool ok,const QString &error){
        m_policyDiskWrite=false;
        if(!ok){failPolicyMutation(error);return;}
        adoptDurableCatalogCache();
        if(m_stopAfterPolicy){recoverPolicyConfiguration();return;}
        dispatchPolicyCommand("finish_configuration_v2");
    };
    if(!m_store.commitConfigurationIntent(completed)){m_policyDiskWrite=false;failPolicyMutation(m_store.error());}
}
void EngineController::policyCommandCompleted(const QString &requestId,const QJsonObject &response) {
    if(!m_policyBusy||requestId!=m_policyRequestId)return;
    const auto operation=m_policyOperation;
    if(response.value("ok").toBool()&&response.value("request_id").toString()!=requestId){
        m_policyState="reconciling";m_policyError=QStringLiteral("内核回执身份不一致，未释放配置写租约。");emit policyChanged();return;
    }
    if(operation=="validate_configuration_v2"||operation=="prepare_configuration_v2"){
        if(!response.value("ok").toBool()){
            if(m_policyRecoveryAction=="validate_pending"&&!m_policyRestartRecovery){m_policyState="reconciling";m_policyError=policyFailureText(response);emit policyChanged();}
            else finishPolicyMutation(false,policyFailureText(response));return;
        }
        const auto digest=response.value("plan_digest").toString();
        if(!QRegularExpression("^[0-9a-f]{64}$").match(digest).hasMatch()) {finishPolicyMutation(false,QStringLiteral("内核未返回有效配置摘要，未保存配置。"));return;}
        if(!m_policyReviewDigest.isEmpty()&&digest!=m_policyReviewDigest){
            if(m_policyOnline){m_policyPrepared=response;failPolicyMutation(QStringLiteral("候选配置已不同于本次审阅，未应用；请重新审阅。"));}
            else finishPolicyMutation(false,QStringLiteral("候选配置已不同于本次审阅，未保存；请重新审阅。"));
            return;
        }
        if(!m_policyOnline){
            if(m_policyRecoveryAction=="validate_committed"){
                if(digest!=m_store.configurationReceipt().value("plan_digest").toString()){m_policyState="reconciling";m_policyError=QStringLiteral("当前规则资源与已提交配置摘要不一致，保持断开。");emit policyChanged();return;}
                completePolicySavedOnly();return;
            }
            if((m_policyRestartRecovery||m_policyRecoveryAction=="validate_pending")&&digest!=m_policyPrepared.value("plan_digest").toString()){
                m_policyState="reconciling";m_policyError=QStringLiteral("待恢复候选的规则资源或摘要已变化，未回放旧凭据。");emit policyChanged();return;
            }
            m_policyState="committing";m_policyDiskWrite=true;emit policyChanged();
            const auto completed=[this](bool ok,const QString &error){m_policyDiskWrite=false;if(ok)completePolicySavedOnly();else if(m_policyRecoveryAction=="validate_pending"&&!m_policyRestartRecovery){m_policyState="reconciling";m_policyError=error;emit policyChanged();}else finishPolicyMutation(false,error);};
            const bool queued=m_policyRestartRecovery?m_store.recoverCatalogIntentOffline(digest,completed):m_policyRecoveryAction=="validate_pending"?m_store.commitConfigurationIntent(completed):
                m_policyCatalog?m_store.saveCatalogOffline(*m_policyCatalog,m_policyCandidateNetwork,requestId,m_policyCandidateRevision,digest,completed):m_store.saveConfigurationOffline(m_policyCandidateNetwork,requestId,m_policyCandidateRevision,digest,completed);
            if(!queued){m_policyDiskWrite=false;finishPolicyMutation(false,m_store.error());}
            return;
        }
        if(response.value("candidate_revision").toString()!=m_policyCandidateRevision||response.value("prepared_token").toString().isEmpty()){
            m_policyState="reconciling";m_policyError=QStringLiteral("内核准备回执与候选版本不一致，未激活配置。");emit policyChanged();return;
        }
        m_policyPrepared=response;m_policyState="persisting_intent";m_policyDiskWrite=true;emit policyChanged();
        const auto completed=[this](bool ok,const QString &error){
                m_policyDiskWrite=false;
                if(!ok){failPolicyMutation(error);return;}
                m_policyIntentDurable=true;
                if(m_stopAfterPolicy){
                    if(m_policyCatalog&&!m_policyCatalog->removedNodeIds().isEmpty()){m_policyState="reconciling";recoverPolicyConfiguration();}
                    else {m_policyRollingBack=true;failPolicyMutation(QStringLiteral("用户停止，取消尚未激活的策略。"));}
                    return;
                }
                m_policyState="activating";emit policyChanged();dispatchPolicyCommand("activate_configuration_v2");
            };
        const bool queued=m_policyCatalog?m_store.beginCatalogIntent(*m_policyCatalog,m_policyCandidateNetwork,requestId,m_policyCandidateRevision,digest,completed)
            :m_store.beginConfigurationIntent(m_policyCandidateNetwork,requestId,m_policyCandidateRevision,digest,completed);
        if(!queued){m_policyDiskWrite=false;failPolicyMutation(m_store.error());}
        return;
    }
    if(operation=="activate_configuration_v2"){
        if(!response.value("ok").toBool()){failPolicyMutation(policyFailureText(response));return;}
        for(const auto &key:QStringList{"generation","engine_epoch","applied_revision","applied_mode"})if(response.contains(key))m_policyPrepared.insert(key,response.value(key));
        const auto ownRequest=m_policyRequestId;
        QTimer::singleShot(2000,this,[this,ownRequest]{
            if(m_policyBusy&&m_policyRequestId==ownRequest&&!m_policyRollingBack&&(m_policyState=="committing"||m_policyState=="activating")){
                m_policyState="reconciling";m_policyError=QStringLiteral("配置保存结果待确认，新请求保持门禁；未因超时猜测回滚。");emit policyChanged();
            }
        });
        finishPolicyDiskCommit();return;
    }
    if(operation=="rollback_configuration_v2"){
        if(!response.value("ok").toBool()){m_policyState="reconciling";m_policyError=QStringLiteral("内核运行计划恢复结果未确认，新请求仍被阻断。");emit policyChanged();return;}
        for(const auto &key:QStringList{"generation","engine_epoch"})if(response.contains(key))m_policyPrepared.insert(key,response.value(key));
        abortPolicyIntent(m_policyError);return;
    }
    if(operation=="finish_configuration_v2"){
        if(response.value("ok").toBool()){
            const auto actual=response.value("receipt").isObject()?response.value("receipt").toObject():response;
            const auto expected=m_policyRollingBack?m_policyBaseReceipt:m_store.configurationReceipt();
            if(actual.value("applied_revision").toString()!=expected.value("saved_revision").toString()||actual.value("plan_digest")!=expected.value("plan_digest")){
                m_policyState="reconciling";m_policyError=QStringLiteral("内核最终回执与磁盘配置不一致，新请求应用结果待恢复。");emit policyChanged();return;
            }
            if(!m_policyRollingBack)m_policyReceipt=actual;
            if(!m_policyRollingBack&&!m_policyRevokedNodeIds.isEmpty()&&m_tests.busy()){
                m_policyWaitingForProbes=true;m_policyState="committing";emit policyChanged();return;
            }
            finishPolicyMutation(!m_policyRollingBack,m_policyRollingBack?m_policyError:QString());return;
        }
        m_policyState="reconciling";m_policyError=policyFailureText(response);emit policyChanged();
        if(++m_policyRecoveryAttempts<=2)dispatchPolicyCommand("configuration_status_v2");return;
    }
    if(operation=="configuration_status_v2"){
        if(!response.value("ok").toBool()){m_policyError=QStringLiteral("内核配置状态暂时无法核对，保持门禁并等待恢复。");emit policyChanged();return;}
        if(m_policyRecoveryAttempts<=2)dispatchPolicyCommand("finish_configuration_v2");
    }
}
void EngineController::connectConfiguredPolicy() {
    if(!canStart())return;
    if(m_policyMigrationRequired||!m_store.configurationV2()){m_policyError=QStringLiteral("请先确认并保存策略配置，再连接。");emit policyChanged();return;}
    startConfiguredSession();
}
void EngineController::completePolicySavedOnly() {
    adoptDurableCatalogCache();
    m_policyOnline=false;m_policyReceipt=m_store.configurationReceipt();
    if(!m_policyRevokedNodeIds.isEmpty()&&m_tests.busy()){
        m_policyWaitingForProbes=true;m_policyState="committing";emit policyChanged();return;
    }
    finishPolicyMutation(true);
}
void EngineController::adoptDurableCatalogCache() {
    if(!m_policyCatalog)return;
    // Disk adoption is authoritative even if the following finish ACK is lost.
    // Do not publish the candidate policy/mode as applied before its receipt.
    m_options.nodes=availableNodes();m_policyCandidateOptions.nodes=m_options.nodes;
}
bool EngineController::recoverPolicyConfiguration() {
    if(m_policyDiskWrite){m_policyError=QStringLiteral("原子保存仍在执行，等待其真实结果后才能恢复。");emit policyChanged();return false;}
    if(m_store.configurationRecoveryRequired()&&!m_policyBusy){
        NodeStore::ImportPlan plan;QJsonObject network;
        if(!m_store.configurationRecoveryPlan(&plan,&network)){m_policyError=m_store.error();emit policyChanged();return false;}
        const auto pending=m_store.pendingConfigurationReceipt();auto options=m_options;options.nodes=scopedNodes(plan.nodes(),network);
        options.dnsConfig=network.value("dns").toObject().toVariantMap();
        const auto document=network.value("policyDocumentV2").toObject();QJsonObject runtime;
        const auto error=RustCoreEngine::configurationV2(options,document,&runtime);
        if(!error.isEmpty()){m_policyError=error;emit policyChanged();return false;}
        m_policyBusy=true;m_policyOnline=false;m_policyRestartRecovery=true;m_policyIntentDurable=true;m_policyRollingBack=false;
        m_policyRequestId=pending.value("request_id").toString();m_policyCandidateRevision=pending.value("candidate_revision").toString();
        m_policyPrepared=pending;m_policyCandidate=document;m_policyCandidateNetwork=network;m_policyCandidateOptions=options;m_policyCandidateOptions.policyDocument=document;
        m_policyRuntimeCandidate=runtime;m_policyCatalog=plan;m_policyCatalogCompletion={};m_policyRecoveryAction="validate_pending";
        m_policyState="preparing";m_policyError.clear();emit policyChanged();dispatchPolicyCommand("validate_configuration_v2");return true;
    }
    if(!m_policyBusy||(m_policyState!="reconciling"&&!m_stopAfterPolicy))return false;
    m_policyOnline=false;
    if(m_store.configurationReceipt().value("request_id").toString()==m_policyRequestId)m_policyRecoveryAction="validate_committed";
    else if(m_policyIntentDurable&&m_policyCatalog&&!m_policyCatalog->removedNodeIds().isEmpty())m_policyRecoveryAction="validate_pending";
    else m_policyRecoveryAction=m_policyIntentDurable?"abort_pending":"cancel_unwritten";
    m_policyState="reconciling";m_policyWaitingForStop=true;
    const bool revokingCredentials=m_policyCatalog&&!m_policyCatalog->removedNodeIds().isEmpty();
    if(m_stopAfterPolicy&&!revokingCredentials)finishStopAfterProxyRelease();
    else m_engine->stop(); // Credential revocation must still fail closed immediately.
    QMetaObject::invokeMethod(this,[this]{
        if(m_policyWaitingForStop&&!processAlive()&&m_engine->status().state==ProxyEngine::State::Stopped)continuePolicyRecoveryAfterStop();
    },Qt::QueuedConnection);
    emit policyChanged();return true;
}
void EngineController::continuePolicyRecoveryAfterStop() {
    if(!m_policyWaitingForStop||processAlive())return;m_policyWaitingForStop=false;
    if(m_policyRecoveryAction=="validate_pending"||m_policyRecoveryAction=="validate_committed"){
        m_policyState="preparing";emit policyChanged();dispatchPolicyCommand("validate_configuration_v2");return;
    }
    if(m_policyRecoveryAction=="abort_pending"){
        m_policyDiskWrite=true;
        if(!m_store.abortConfigurationIntent([this](bool ok,const QString &error){
            m_policyDiskWrite=false;
            if(ok)finishPolicyMutation(false,QStringLiteral("运行核心已停止，上次提交的配置已保留。"));
            else {m_policyError=error;m_policyState="reconciling";emit policyChanged();}
        })){m_policyDiskWrite=false;m_policyError=QStringLiteral("无法确认意图清理结果，保持断开。");emit policyChanged();}
        return;
    }
    finishPolicyMutation(false,QStringLiteral("未写入的候选已取消，运行核心已停止。"));
}
