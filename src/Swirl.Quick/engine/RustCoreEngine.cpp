#include "RustCoreEngine.h"
#include "RustDnsConfiguration.h"
#include "XrayJsonBridge.h"
#include "NativeNodeBridge.h"
#include "RouteObservation.h"
#include "app/NativeTunRecovery.h"
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QDateTime>
#include <QUuid>
#include <QSet>
#include <QHostAddress>
#include <QRegularExpression>
#include <QCryptographicHash>
#include <algorithm>
#include <functional>
#include <limits>

#ifdef SWIRL_PRIVATE_UI_QUOTA
QString PrivateUiDnsTrust::bindingDigest() const {
 return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(m_binding).toJson(QJsonDocument::Compact),QCryptographicHash::Sha256).toHex());
}
bool PrivateUiDnsTrust::snapshot(QJsonObject *snapshot) const {
 auto &library=RustCoreLibrary::instance();
 if(!snapshot||!library.load()||library.expectedSourceSha()!=m_source)return false;
 const auto command=library.privateUiQuota();if(!command)return false;
 auto request=m_binding;request["op"]="snapshot";
 const auto input=QJsonDocument(request).toJson(QJsonDocument::Compact);QByteArray output(16*1024,Qt::Uninitialized);
 const auto size=command(reinterpret_cast<const unsigned char *>(input.constData()),size_t(input.size()),
     reinterpret_cast<unsigned char *>(output.data()),size_t(output.size()));
 if(size<=0||size>output.size())return false;output.resize(size);
 const auto value=QJsonDocument::fromJson(output).object();
 if(value.value("ok")!=QJsonValue(true)||value.value("op")!=QJsonValue("snapshot")
     ||value.value("source_sha")!=QJsonValue(m_source))return false;
 for(auto it=m_binding.begin();it!=m_binding.end();++it)if(value.value(it.key())!=it.value())return false;
 const auto guard=value.value("guard").toObject();
 if(guard.value("connection_limit")!=QJsonValue(6)||guard.value("timeout_ms")!=QJsonValue(8000))return false;
 *snapshot=guard;return true;
}
QString PrivateUiDnsTrust::apply(QJsonObject *dns) const {
 const QJsonObject tlsConfig{{"server_name","127.0.0.1"},{"alpn",QJsonArray{"dot"}}};
 const QJsonObject serverConfig{{"address",m_endpoint},{"tls",tlsConfig}};
 const QJsonObject expected{{"hosts",QJsonArray{}},{"force_proxy_hosts",false},{"servers",QJsonArray{}},
     {"use_system_hosts",false},{"query_family","ipv4_only"},{"tls_servers",QJsonArray{serverConfig}}};
 QJsonObject guard;
 if(!dns||*dns!=expected||m_ca.isEmpty()||m_ca.size()>16384||!snapshot(&guard)
     ||guard.value("stopped")!=QJsonValue(false)||guard.value("timed_out")!=QJsonValue(false))
     return QStringLiteral("PrivateUiDnsTrustRejected");
 auto servers=dns->value("tls_servers").toArray();auto server=servers.first().toObject();auto tls=server.value("tls").toObject();
 tls["ca_der_base64"]=QString::fromLatin1(m_ca.toBase64());server["tls"]=tls;servers[0]=server;(*dns)["tls_servers"]=servers;
 return {};
}
#endif

namespace {
QString recoveryRequiredMessage(){
 return QStringLiteral("上次 TUN 网络恢复尚未确认。请点击“恢复网络”，授权恢复 Swirl 的网络设置后再连接。");
}
const QStringList &privateSubnets(){
 static const QStringList values{"127.0.0.0/8","10.0.0.0/8","172.16.0.0/12","192.168.0.0/16","169.254.0.0/16","100.64.0.0/10","::1/128","fc00::/7","fe80::/10"};
 return values;
}
QString dnsConfiguration(const EngineStartOptions &o,QJsonObject *output){
 const auto error=SwirlRustDns::configuration(o.dnsConfig,output);if(!error.isEmpty())return error;
 if(o.internalProbePhysicalEgress&&output->value("servers").toArray().isEmpty()){
  const auto secure=SwirlRustDns::requireEncrypted(output);if(!secure.isEmpty())return secure;
 }
#ifdef SWIRL_PRIVATE_UI_QUOTA
 if(o.privateUiDnsTrust)return o.privateUiDnsTrust->apply(output);
#endif
 return {};
}

QString routingConfiguration(const EngineStartOptions &o,const QString &selected,QJsonArray *nodes,QJsonArray *rules,QJsonArray *selectors){
 if(o.directSession||o.routingMode!="rule")return {};
 if(o.customRules.size()>1000)return "Rust 自定义规则数量超过限制。";
 QSet<QString> reserved;for(const auto &n:o.nodes)reserved.insert(n.id);
 const auto unique=[&](const QString &base){QString id=base;int suffix=0;while(reserved.contains(id))id=base+'-'+QString::number(++suffix);reserved.insert(id);return id;};
 const auto direct=unique("swirl-rule-direct"),reject=unique("swirl-rule-reject");
 bool needsDirect=o.smartRouting,needsReject=false;int index=0;
 QHash<QString,QString> groups;QSet<QString> included{selected};
 const auto invalidGroup=[] {return QString("Rust 策略组参数无效或尚未支持；配置保持原值，未忽略该组。");};
 const auto includeNode=[&](const QString &id){
  if(id.isEmpty())return false;if(included.contains(id))return true;
  // Both a rule leaf and a group member use the selected-node converter, so
  // neither boundary can discard protocol, transport or authentication fields.
  auto leaf=o;leaf.customGroups.clear();leaf.customRules.clear();leaf.routingMode="global";leaf.smartRouting=false;leaf.selectedNodeId=id;
  QJsonObject config;if(!RustCoreEngine::configuration(leaf,&config).isEmpty())return false;
  nodes->append(config.value("nodes").toArray().first());included.insert(id);return nodes->size()<=512;
 };
 if(o.customGroups.size()>128)return "Rust 策略组数量超过限制。";
 // Allocate every name before resolving members so forward references have
 // the same meaning as backward references. Node IDs and group names may not
 // be ambiguous, and generated IR IDs never collide with stored node IDs.
 for(const auto &value:o.customGroups){
  if(!QJsonValue::fromVariant(value).isObject())return invalidGroup();
  const auto group=QJsonObject::fromVariantMap(value.toMap());
  const auto name=group.value("name").toString();
  if(name.isEmpty()||name!=name.trimmed()||name.size()>100||name.contains(QRegularExpression("[,\\x00-\\x1f\\x7f]"))||QStringList{"DIRECT","REJECT","SWIRL","GLOBAL"}.contains(name)||groups.contains(name))return invalidGroup();
  for(const auto &node:o.nodes)if(node.id==name)return invalidGroup();
  groups.insert(name,unique("swirl-group-"+QString::number(groups.size())));
 }
 QHash<QString,QStringList> edges;int automaticCount=0,probeCount=0;
 for(const auto &value:o.customGroups){
  const auto group=QJsonObject::fromVariantMap(value.toMap());const auto name=group.value("name").toString();
  const auto type=group.value("type").toString();const bool manual=type=="select";
  if(!QStringList{"select","url-test","fallback","load-balance"}.contains(type)||!group.value("proxies").isArray())return invalidGroup();
  const QStringList allowed=manual?QStringList{"name","type","proxies","default-selected","url","interval"}
   :QStringList{"name","type","proxies","url","interval","timeout","expected-status","tolerance","strategy"};
  for(auto it=group.begin();it!=group.end();++it)if(!allowed.contains(it.key()))return invalidGroup();
  QJsonObject selector{{"id",groups.value(name)}};
  if(manual){
   // The existing editor writes these exact placeholders on manual groups.
   // Custom probe settings must not be silently discarded on select groups.
   if(group.contains("url")&&group.value("url").toString()!="https://www.gstatic.com/generate_204")return invalidGroup();
   if(group.contains("interval")&&(!group.value("interval").isDouble()||group.value("interval").toDouble()!=300))return invalidGroup();
  }else{
   if(type=="load-balance"){
    // Mihomo defaults to hashing, while native Swirl implements per-session
    // round robin. An absent/different strategy cannot be safely translated.
    if(group.value("strategy").toString()!="round-robin")return "Rust 负载均衡目前只支持显式 strategy=round-robin；未将默认哈希策略改成轮询。";
   }else if(group.contains("strategy"))return invalidGroup();
   const auto integer=[&](const QString &key,int fallback,int low,int high){
    if(!group.contains(key))return fallback;const auto v=group.value(key);
    if(!v.isDouble()||v.toDouble()<low||v.toDouble()>high||v.toDouble()!=v.toInt())return -1;return v.toInt();
   };
   // URL is explicit. Seconds in existing Qt groups become milliseconds in
   // Swirl IR. The exact expected status defaults to the editor's 204 target.
   const auto text=group.value("url").toString();const QUrl url(text,QUrl::StrictMode);
   const auto host=url.host();const auto address=QHostAddress(host);
   const QRegularExpression hostSyntax("^[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?(?:\\.[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?)*$");
   if(text.size()>2048||!QRegularExpression("^[\\x21-\\x7e]+$").match(text).hasMatch()||text.contains('\\')||!url.isValid()
    ||!QStringList{"http","https"}.contains(url.scheme())||!url.userInfo().isEmpty()||url.hasFragment()||url.authority().contains('@')
    ||host.isEmpty()||host.size()>253||(!address.scopeId().isEmpty())||(address.isNull()&&!hostSyntax.match(host).hasMatch())||url.port(80)<1)return invalidGroup();
   const int interval=integer("interval",300,1,3600),timeout=integer("timeout",5000,100,30000),status=integer("expected-status",204,200,299),tolerance=integer("tolerance",0,0,10000);
   if(interval<0||timeout<0||timeout>interval*1000||status<0||tolerance<0||(type!="url-test"&&tolerance!=0))return invalidGroup();
   selector["strategy"]=type=="url-test"?"url_test":type=="fallback"?"fallback":"load_balance";
   selector["probe"]=QJsonObject{{"url",text},{"interval_ms",interval*1000},{"timeout_ms",timeout},{"expected_status",status},{"tolerance_ms",tolerance}};
  }
  const auto members=group.value("proxies").toArray();if(members.isEmpty()||members.size()>(manual?512:64))return invalidGroup();
  if(!manual&&(++automaticCount>32||(probeCount+=members.size())>512))return invalidGroup();
  QJsonArray mapped;QSet<QString> seen;QHash<QString,QString> memberIds;
  for(const auto &memberValue:members){
   if(!memberValue.isString())return invalidGroup();const auto member=memberValue.toString();if(member.isEmpty()||seen.contains(member))return invalidGroup();seen.insert(member);
   QString id=member;
   if(member=="DIRECT"){id=direct;needsDirect=true;}
   else if(member=="REJECT"){if(!manual)return invalidGroup();id=reject;needsReject=true;}
   else if(groups.contains(member)){
    if(!manual)return "Rust 自动策略组成员必须是具体节点；尚未支持自动组探测嵌套组。";
    id=groups.value(member);edges[name].append(member);
   }
   else if(!included.contains(member)){
    if(!includeNode(member))return invalidGroup();
   }
   memberIds.insert(member,id);mapped.append(id);
  }
  selector["members"]=mapped;
  if(manual){
   QString chosen=members.first().toString();
   if(group.contains("default-selected")){if(!group.value("default-selected").isString())return invalidGroup();chosen=group.value("default-selected").toString();}
   if(!memberIds.contains(chosen))return invalidGroup();selector["selected"]=memberIds.value(chosen);
  }
  selectors->append(selector);
 }
 // Validate every edge, including inactive alternatives. This mirrors the
 // native IR's 16-group depth bound before saving or activating Qt settings.
 QSet<QString> visiting;QHash<QString,int> depths;
 const std::function<int(const QString &)> depth=[&](const QString &name){
  if(visiting.contains(name))return 17;if(depths.contains(name))return depths.value(name);
  visiting.insert(name);int longest=1;for(const auto &member:edges.value(name)){longest=qMax(longest,1+depth(member));if(longest>16)break;}
  visiting.remove(name);depths.insert(name,longest);return longest;
 };
 for(auto it=groups.cbegin();it!=groups.cend();++it)if(depth(it.key())>16)return "Rust 策略组存在循环或超过 16 层嵌套；未应用配置。";
 QJsonObject finalRule;QHash<QByteArray,QPair<int,QString>> seenRules;
 for(const auto &line:o.customRules){
  ++index;const auto invalid=[index]{return QString("第 %1 条规则无效或 Rust 尚未支持；未忽略该规则。").arg(index);};
  if(line.size()>2300||line.contains('\n')||line.contains('\r')||line.contains(QChar(0)))return invalid();
  auto parts=line.split(',');for(auto &part:parts)part=part.trimmed();
  const auto type=parts.value(0);const bool final=type=="MATCH";
  if(final&&o.nativePrivateRouting&&index!=o.customRules.size())return QString("MATCH 必须是最后一条用户规则；第 %1 条之后的规则不会被执行。").arg(index);
  const bool cidr=type=="IP-CIDR"||type=="IP-CIDR6";
  const bool noResolve=cidr&&parts.size()==4&&parts[3]=="no-resolve";
  if(parts.size()!=(final?2:3)&&!noResolve)return invalid();
  const auto pattern=final?QString():parts[1];const auto policy=parts[final?1:2];
  QJsonObject matcher;
  if(final)matcher={{"type","match"}};
  else if(type=="DOMAIN"||type=="DOMAIN-SUFFIX"){
   if(pattern.size()>253||!QRegularExpression("^[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?(?:\\.[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?)*$").match(pattern).hasMatch())return invalid();
   matcher={{"type",type=="DOMAIN"?"domain":"domain_suffix"},{"value",pattern.toLower()}};
  }else if(type=="DOMAIN-KEYWORD"){
   if(!QRegularExpression("^[A-Za-z0-9_.-]{1,253}$").match(pattern).hasMatch())return invalid();
   matcher={{"type","domain_keyword"},{"value",pattern.toLower()}};
  }else if(cidr||type=="SRC-IP-CIDR"){
   if(!pattern.contains('/'))return invalid();
   const auto subnet=QHostAddress::parseSubnet(pattern);
   if(subnet.first.isNull()||subnet.second<0||(type=="IP-CIDR"&&subnet.first.protocol()!=QAbstractSocket::IPv4Protocol)||(type=="IP-CIDR6"&&subnet.first.protocol()!=QAbstractSocket::IPv6Protocol))return invalid();
   matcher={{"type",cidr?"cidr":"source_cidr"},{"value",subnet.first.toString()+"/"+QString::number(subnet.second)}};
   if(cidr)matcher["resolve"]=!noResolve;
  }else if(type=="DST-PORT"){
   bool ok=false;const auto port=pattern.toUInt(&ok);
   if(!ok||port==0||port>65535||!QRegularExpression("^[0-9]+$").match(pattern).hasMatch())return invalid();
   matcher={{"type","destination_port"},{"value",int(port)}};
  }else return invalid();
  QString outbound;
  if(policy=="SWIRL")outbound=selected;
  else if(policy=="DIRECT"){outbound=direct;needsDirect=true;}
  else if(policy=="REJECT"){outbound=reject;needsReject=true;}
  else if(groups.contains(policy))outbound=groups.value(policy);
  else if(includeNode(policy))outbound=policy;
  else return invalid();
  if(o.nativePrivateRouting){
   const auto key=QJsonDocument(matcher).toJson(QJsonDocument::Compact);
   if(seenRules.contains(key)&&seenRules.value(key).second!=outbound)
    return QString("第 %1 条规则与第 %2 条规则的匹配条件相同但出站不同；前者会遮蔽后者，未应用配置。").arg(seenRules.value(key).first).arg(index);
   if(!seenRules.contains(key))seenRules.insert(key,{index,outbound});
  }
  const QJsonObject mapped{{"matcher",matcher},{"outbound",outbound}};
  if(final&&o.nativePrivateRouting)finalRule=mapped;else rules->append(mapped);
 }
 if(o.nativePrivateRouting){
  needsDirect=true;
  for(const auto &subnet:privateSubnets())
   rules->append(QJsonObject{{"matcher",QJsonObject{{"type","cidr"},{"value",subnet},{"resolve",false}}},{"outbound",direct}});
  rules->append(QJsonObject{{"matcher",QJsonObject{{"type","domain"},{"value","localhost"}}},{"outbound",direct}});
  rules->append(QJsonObject{{"matcher",QJsonObject{{"type","domain_suffix"},{"value","local"}}},{"outbound",direct}});
 }
 if(!finalRule.isEmpty())rules->append(finalRule);
 if(needsDirect)nodes->append(QJsonObject{{"id",direct},{"outbound",QJsonObject{{"type","direct"}}}});
 if(needsReject)nodes->append(QJsonObject{{"id",reject},{"outbound",QJsonObject{{"type","reject"}}}});
 if(nodes->size()>512)return invalidGroup();
 return {};
}
}

RustCoreEngine::RustCoreEngine(QObject *parent):ProxyEngine(parent){
 m_poll.setInterval(250);connect(&m_poll,&QTimer::timeout,this,&RustCoreEngine::refresh);
 m_status.engineName="Swirl Core Rust";m_status.engineKind="rust";
 m_tunRecoveryState=nativeTunRecoveryState();m_tunRecoveryRequired=m_tunRecoveryState!=NativeTunRecoveryState::Clear;
 if(m_tunRecoveryRequired){m_status.state=State::Failed;m_status.error=Error::OwnershipFailed;m_status.message=recoveryRequiredMessage();}
}
// Owners can destroy their telemetry members before their engine member.
// Shutdown during destruction must not signal those partially destroyed owners.
RustCoreEngine::~RustCoreEngine(){disconnect();stop();}
QString RustCoreEngine::configurationSummary()const{return "Swirl Core Rust · Mixed HTTP/SOCKS5 · 原生 TCP/有界 UDP · 无外部内核回退";}
QString RustCoreEngine::validateNetworkConfiguration(const QList<ProxyNode> &nodes,const QVariantMap &dns,const QStringList &rules,const QVariantList &groups,bool nativePrivateRouting){
 EngineStartOptions options;options.nodes=nodes;options.dnsConfig=dns;options.customRules=rules;options.customGroups=groups;options.routingMode="rule";options.nativePrivateRouting=nativePrivateRouting;
 QJsonObject mappedDns;const auto error=dnsConfiguration(options,&mappedDns);if(!error.isEmpty())return error;
 QJsonArray mapped,mappedRules,selectors;return routingConfiguration(options,{},&mapped,&mappedRules,&selectors);
}
QString RustCoreEngine::validatePolicyGroups(const QList<ProxyNode> &nodes,const QVariantList &groups){
 EngineStartOptions options;options.nodes=nodes;options.customGroups=groups;
 QJsonArray mapped,rules,selectors;return routingConfiguration(options,{},&mapped,&rules,&selectors);
}
QVariantList RustCoreEngine::routingRules()const{return routingRulesForOptions(m_options);}
QVariantList RustCoreEngine::routingRulesForOptions(const EngineStartOptions &options){
 if(!options.policyDocument.isEmpty()){
  const auto document=options.policyDocument;const auto mode=document.value("mode").toString();QVariantList result;int order=0;
  const auto label=[&](const QJsonObject &target){
   const auto kind=target.value("kind").toString(),id=target.value("id").toString();
   if(kind=="direct")return QString("DIRECT");if(kind=="reject")return QString("REJECT");
   for(const auto &entry:document.value("missing_targets").toArray())if(entry.toObject().value("kind")==QJsonValue(kind)&&entry.toObject().value("id")==QJsonValue(id))return QStringLiteral("出口已删除");
   if(kind=="node")for(const auto &node:options.nodes)if(node.id==id)return node.name;
   if(kind=="group")for(const auto &entry:document.value("groups").toArray())if(entry.toObject().value("id")==QJsonValue(id))return entry.toObject().value("name").toString();
   return kind=="unconfigured"?QStringLiteral("未配置"):QStringLiteral("出口已删除");
  };
  const auto encoded=[](const QJsonObject &target){const auto kind=target.value("kind").toString();return kind=="direct"?QString("DIRECT"):kind=="reject"?QString("REJECT"):kind+':'+target.value("id").toString();};
  const auto append=[&](const QString &id,const QString &type,const QString &pattern,const QJsonObject &target,int customIndex=-1){
   QVariantMap row{{"id",id},{"order",order++},{"type",type},{"pattern",pattern},{"policy",label(target)},{"policyTarget",encoded(target)},{"hits","—"}};
   if(customIndex>=0)row.insert("customIndex",customIndex);result.append(row);
  };
  if(mode!="direct"){
   for(const auto &subnet:privateSubnets())append("local:"+subnet,subnet.contains(':')?"IP-CIDR6":"IP-CIDR",subnet,{{"kind","direct"}});
   append("local:localhost","DOMAIN","localhost",{{"kind","direct"}});append("local:local","DOMAIN-SUFFIX","local",{{"kind","direct"}});
  }
  const auto appendRules=[&](const QJsonArray &rules,bool editable){
   QList<QPair<int,QJsonObject>> sorted;for(int i=0;i<rules.size();++i)sorted.append({i,rules[i].toObject()});
   std::stable_sort(sorted.begin(),sorted.end(),[](const auto &a,const auto &b){return a.second.value("priority").toDouble()<b.second.value("priority").toDouble();});
   for(const auto &entry:sorted){
    const auto rule=entry.second;if(!rule.value("enabled").toBool(true))continue;const auto matcher=rule.value("matcher").toObject();
    const auto kind=matcher.value("type").toString();const auto value=matcher.value("value");
    const auto type=kind=="match"?"MATCH":kind=="domain"?"DOMAIN":kind=="domain_suffix"?"DOMAIN-SUFFIX":kind=="domain_keyword"?"DOMAIN-KEYWORD":kind=="source_cidr"?"SRC-IP-CIDR":kind=="destination_port"?"DST-PORT":value.toString().contains(':')?"IP-CIDR6":"IP-CIDR";
    append(rule.value("id").toString(),type,kind=="match"?QString():value.isString()?value.toString():QString::number(value.toInt()),rule.value("target").toObject(),editable?entry.first:-1);
   }
  };
  if(mode=="rule"){
   appendRules(document.value("explicit_direct_rules").toArray(),false);
   QList<QJsonObject> services;for(const auto &entry:document.value("service_policies").toArray())services.append(entry.toObject());
   std::stable_sort(services.begin(),services.end(),[](const auto &a,const auto &b){return a.value("priority").toDouble()<b.value("priority").toDouble();});
   for(const auto &service:services)if(service.value("enabled").toBool()){
    int index=0;for(const auto &entry:service.value("domains").toArray()){
     const auto domain=entry.toObject();append(service.value("id").toString()+':'+QString::number(index++),domain.value("type")==QJsonValue("domain")?"DOMAIN":"DOMAIN-SUFFIX",domain.value("value").toString(),service.value("target").toObject());
    }
   }
   append("china:domains","RULE-SET",QStringLiteral("中国域名规则库"),{{"kind","direct"}});
   append("china:ips","RULE-SET",QStringLiteral("中国 IPv4 / IPv6 规则库"),{{"kind","direct"}});
   appendRules(document.value("custom_rules").toArray(),true);
  }
  append("policy:default","FINAL","",mode=="direct"?QJsonObject{{"kind","direct"}}:document.value("default_policy").toObject().value("target").toObject());
  return result;
 }
 QVariantList rows;int order=0;const bool direct=options.directSession||options.routingMode=="direct";
 QVariantMap terminal;
 if(!direct&&options.routingMode=="rule")for(int index=0;index<options.customRules.size();++index){
  const auto parts=options.customRules[index].split(',');const bool final=parts.value(0).trimmed()=="MATCH";
  QVariantMap row{{"id",QString::number(index)},{"order",order},{"customIndex",index},{"type",final?"FINAL":parts.value(0).trimmed()},{"pattern",final?QString():parts.value(1).trimmed()},{"policy",parts.value(final?1:2).trimmed()},{"hits","—"}};
  if(final&&options.nativePrivateRouting)terminal=row;else {rows.append(row);++order;}
 }
 if(!direct&&options.routingMode=="rule"&&options.nativePrivateRouting){
  for(const auto &subnet:privateSubnets())rows.append(QVariantMap{{"id","private-"+QString::number(order)},{"order",order++},{"type",subnet.contains(':')?"IP-CIDR6":"IP-CIDR"},{"pattern",subnet},{"policy","DIRECT"},{"hits","—"}});
  for(const auto &pattern:QStringList{"localhost","local"})rows.append(QVariantMap{{"id","private-"+QString::number(order)},{"order",order++},{"type",pattern=="localhost"?"DOMAIN":"DOMAIN-SUFFIX"},{"pattern",pattern},{"policy","DIRECT"},{"hits","—"}});
  if(!terminal.isEmpty()){terminal["order"]=order++;rows.append(terminal);}
 }
 if(terminal.isEmpty())rows.append(QVariantMap{{"id","final"},{"order",order},{"type","FINAL"},{"pattern",""},{"policy",direct?"DIRECT":"SWIRL"},{"hits","—"}});
 return rows;
}
QString RustCoreEngine::configuration(const EngineStartOptions &o,QJsonObject *output){
 if(o.internalProbePhysicalEgress&&(!o.internalProbeListener||!o.policyDocument.isEmpty()))return QStringLiteral("物理测速出口仅供独立节点检测使用，未改变活动会话的网络路径。");
 if(!o.policyDocument.isEmpty())return configurationV2(o,o.policyDocument,output);
 if(o.proxyPort==0&&!o.internalProbeListener)return "本机代理端口无效，请设置 1 至 65535 之间的端口。";
 if(o.internalProbeListener&&o.proxyPort!=0)return "内部节点检测监听必须由 Rust 自动分配端口。";
 if(o.tunEnabled||o.gatewayForwarding)return "旧版策略入口不支持 TUN 或网关转发。请在“概览”关闭增强模式与网关转发后重试。";
 if(o.allowLan)return "旧版 allowLan 选项不能扩大本机监听范围；请使用独立的原生局域网代理入口。";
 if(o.meteredNetwork)return "当前会话要求计费网络模式，但 Rust 版尚未支持。请在“设置”关闭计费网络模式后重试。";
 if(o.routingMode!="global"&&o.routingMode!="rule"&&o.routingMode!="direct")return "Rust 路由模式无效。";
 QJsonObject dns;const auto dnsError=dnsConfiguration(o,&dns);if(!dnsError.isEmpty())return dnsError;
 QJsonArray nodes;QString selected=o.selectedNodeId;
 if(o.directSession||o.routingMode=="direct") {selected="explicit-direct";nodes.append(QJsonObject{{"id",selected},{"outbound",QJsonObject{{"type","direct"}}}});}
 else {
  // First map the default route. Policy groups add their referenced members.
  // Unreferenced unsupported imports remain in NodeStore without activation.
  const auto appendNodeOutbound=[&](const ProxyNode &n)->QString{
   if(n.isXray()){
    // Persisted capability/cache fields are display data, never authority to
    // start a proxy. Replay the exact bounded source through the Rust parser
    // and converter each time this node enters a selected or rule route.
    if(!ProxyNode::validate(n).isEmpty())return "JSON 节点来源或标识无效；请重新导入。";
    QJsonObject outbound;const auto error=XrayJsonBridge::executableOutbound(n,&outbound);
    if(!error.isEmpty())return error;
    nodes.append(QJsonObject{{"id",n.id},{"outbound",outbound}});return {};
   }
   if(!n.conversionIssues.isEmpty()||!ProxyNode::validate(n).isEmpty())return "节点含无效或未映射参数，Rust 拒绝执行。";
   const bool reality=n.protocol=="vless"&&n.parameters.contains("reality-opts");
   // Check the preserved sing-box requirement before accepting its normalized
   // profile. A default inferred by the importer cannot authorize a browser
   // handshake, and a source profile named rustls does not implement uTLS.
   const auto sourceTls=n.originalConfiguration.value("tls").toObject();
   if(sourceTls.contains("utls")){
    if(!sourceTls.value("utls").isObject())return "源配置 uTLS 参数类型无效。";
    const auto utls=sourceTls.value("utls").toObject();
    for(auto p=utls.begin();p!=utls.end();++p)if(p.key()!="enabled"&&p.key()!="fingerprint")return "源配置 uTLS 含未映射参数；未丢弃原值。";
    if(utls.value("enabled")==QJsonValue(true)){
     const auto fingerprint=utls.value("fingerprint");
     if(!reality||sourceTls.value("enabled")!=QJsonValue(true)||sourceTls.value("reality").toObject().value("enabled")!=QJsonValue(true)||!fingerprint.isString()||!QStringList{"chrome","chrome_133"}.contains(fingerprint.toString()))return "源配置 uTLS 仅支持 REALITY 的显式 chrome 或 chrome_133 指纹；未替换原值。";
     if(fingerprint!=n.parameters.value("client-fingerprint"))return "源配置 uTLS 指纹与节点指纹冲突；未覆盖原值。";
    }else if((!utls.value("enabled").isUndefined()&&utls.value("enabled")!=QJsonValue(false))||utls.contains("fingerprint"))return "源配置 uTLS 未明确启用却含指纹要求；未丢弃原值。";
   }
   if(reality&&n.originalConfiguration.value("_swirl-default-client-fingerprint").toBool())return "REALITY 需要源配置明确声明受支持的指纹；未执行导入时推断的默认值。";
   // The same Rust inspector owns non-JSON protocol, transport and UDP
   // mapping. No stale C++ protocol allowlist can hide completed Rust work.
   QJsonObject outbound;const auto error=NativeNodeBridge::executableOutbound(n,&outbound);
   if(!error.isEmpty())return error;
   nodes.append(QJsonObject{{"id",n.id},{"outbound",outbound}});return {};
  };
  const auto it=std::find_if(o.nodes.cbegin(),o.nodes.cend(),[&](const auto &n){return n.id==selected;});
  if(it==o.nodes.cend())return "未选择节点。";
  const auto selectedError=appendNodeOutbound(*it);
  if(!selectedError.isEmpty())return selectedError;
  // An isolated latency sweep dials several nodes inside one engine, so that
  // engine maps every requested node. NodeTestService pre-validates each row
  // and keeps its explicit per-node failure; a row that still fails here is
  // simply not dialable and must not break the whole sweep.
  if(o.probeAllNodes&&o.internalProbeListener)
   for(const auto &extra:o.nodes)if(extra.id!=selected)appendNodeOutbound(extra);
 }
 QJsonArray rules,selectors;const auto routingError=routingConfiguration(o,selected,&nodes,&rules,&selectors);if(!routingError.isEmpty())return routingError;
 QJsonObject config{{"schema",1},{"listen",QString("127.0.0.1:%1").arg(o.proxyPort)},{"selected",selected},{"nodes",nodes},{"rules",rules},{"selectors",selectors},{"dns",dns},{"smart_routing",o.smartRouting&&o.routingMode=="rule"&&!o.directSession},
  {"limits",QJsonObject{{"max_connections",128},{"handshake_timeout_ms",qBound(100,o.startupTimeoutMs,30000)}}}};
 if(o.smartRouting&&o.routingMode=="rule"&&!o.directSession&&!o.rulesDirectory.isEmpty())
  config["china_rules_directory"]=o.rulesDirectory;
 if(!o.inboundUsername.isEmpty()||!o.inboundPassword.isEmpty())config["inbound_auth"]=QJsonObject{{"username",o.inboundUsername},{"password",o.inboundPassword}};
 *output=config;return {};
}
QString RustCoreEngine::configurationV2(const EngineStartOptions &options,const QJsonObject &policy,QJsonObject *output){
 if(QJsonDocument(policy).toJson(QJsonDocument::Compact).size()>1024*1024)return QStringLiteral("策略文档超过控制协议上限，未截断配置。");
#ifndef Q_OS_WIN
 if(options.tunEnabled)return QStringLiteral("当前平台尚未接入原生 TUN。");
#endif
 if(options.gatewayForwarding)return QStringLiteral("网关转发尚未接入本产品入口。");
 QSet<QString> referenced,missing;
 const std::function<void(const QJsonValue &)> visit=[&](const QJsonValue &value){
  if(value.isArray()){for(const auto &entry:value.toArray())visit(entry);return;}
  if(!value.isObject())return;const auto object=value.toObject();
  if(object.value("kind")==QJsonValue("node")&&object.value("id").isString())referenced.insert(object.value("id").toString());
  for(auto it=object.begin();it!=object.end();++it)if(it.key()!="missing_targets")visit(it.value());
 };
 visit(policy);
 for(const auto &entry:policy.value("missing_targets").toArray())if(entry.toObject().value("kind")==QJsonValue("node"))missing.insert(entry.toObject().value("id").toString());
 auto base=options;base.policyDocument={};base.routingMode="global";base.directSession=true;base.smartRouting=false;base.tunEnabled=false;
 base.customGroups.clear();base.customRules.clear();QJsonObject config;
 const auto baseError=configuration(base,&config);if(!baseError.isEmpty())return baseError;
 if(options.tunEnabled){
  auto dns=config.value("dns").toObject();const auto error=SwirlRustDns::requireEncrypted(&dns);
  if(!error.isEmpty())return error;config["dns"]=dns;
 }
 QJsonArray nodes;QJsonObject sources;
 auto ordered=referenced.values();std::sort(ordered.begin(),ordered.end());
 for(const auto &id:ordered){
  const auto found=std::find_if(options.nodes.cbegin(),options.nodes.cend(),[&](const auto &node){return node.id==id;});
  if(found==options.nodes.cend()){
   if(missing.contains(id))continue;
   return QStringLiteral("策略引用了不存在的节点；请重新选择出口。");
  }
  auto leaf=base;leaf.directSession=false;leaf.selectedNodeId=id;QJsonObject mapped;
  const auto error=configuration(leaf,&mapped);if(!error.isEmpty())return error;
  const auto row=mapped.value("nodes").toArray();if(row.size()!=1)return QStringLiteral("节点转换结果无效；未应用配置。");
  nodes.append(row.first());if(nodes.size()>512)return QStringLiteral("当前运行策略引用超过 512 个有效节点；未截断配置。");
  if(!found->sourceId.isEmpty())sources.insert(id,found->sourceId);
 }
 for(const auto &key:QStringList{"selected","rules","selectors","smart_routing"})config.remove(key);
 config.insert("schema",2);config.insert("nodes",nodes);config.insert("policy",policy);config.insert("node_sources",sources);
 if(!options.rulesDirectory.isEmpty())config.insert("china_rules_directory",options.rulesDirectory);
 *output=config;return {};
}
QJsonObject RustCoreEngine::validateConfigurationV2(const EngineStartOptions &options,const QJsonObject &policy,const QString &requestId){
 QJsonObject candidate;const auto error=configurationV2(options,policy,&candidate);
 if(!error.isEmpty())return {{"ok",false},{"code","InvalidCandidate"},{"error",error},{"phase","prepare"},{"request_id",requestId}};
 auto &library=RustCoreLibrary::instance();if(!library.load())return {{"ok",false},{"code","RustLibraryUnavailable"},{"error",library.errorString()},{"phase","prepare"},{"request_id",requestId}};
 if(!library.supportsConfigurationV2())return {{"ok",false},{"code","UnsupportedCapability"},{"phase","prepare"},{"request_id",requestId}};
 const auto command=library.command();auto input=QJsonDocument(QJsonObject{{"control_schema",2},{"op","validate_configuration_v2"},{"request_id",requestId},{"candidate",candidate}}).toJson(QJsonDocument::Compact);
 if(input.size()>1024*1024){input.fill('\0');return {{"ok",false},{"code","RequestTooLarge"},{"phase","prepare"},{"request_id",requestId}};}
 QByteArray bytes(1024*1024,Qt::Uninitialized);const auto count=command(reinterpret_cast<const unsigned char *>(input.constData()),size_t(input.size()),reinterpret_cast<unsigned char *>(bytes.data()),size_t(bytes.size()));input.fill('\0');
 if(count<=0||count>bytes.size())return {{"ok",false},{"code","RustAbiFailure"},{"phase","prepare"},{"request_id",requestId}};
 bytes.resize(count);QJsonParseError parse;const auto document=QJsonDocument::fromJson(bytes,&parse);bytes.fill('\0');
 if(parse.error!=QJsonParseError::NoError||!document.isObject())return {{"ok",false},{"code","InvalidResponse"},{"phase","prepare"},{"request_id",requestId}};
 return document.object();
}
QJsonObject RustCoreEngine::call(QJsonObject command){
 if(m_brokerSession)return m_tunBroker.running()?m_tunBroker.command(command):QJsonObject{{"ok",false},{"error","TunBrokerDisconnected"}};
 if(!m_command)return {{"ok",false},{"error","RustLibraryUnavailable"}};
 auto input=QJsonDocument(command).toJson(QJsonDocument::Compact);QByteArray output(1024*1024,Qt::Uninitialized);
 if(input.size()>1024*1024){input.fill('\0');return {{"ok",false},{"error","RequestTooLarge"},{"code","RequestTooLarge"}};}
 const auto count=m_command(reinterpret_cast<const unsigned char *>(input.constData()),size_t(input.size()),reinterpret_cast<unsigned char *>(output.data()),size_t(output.size()));input.fill('\0');
 if(count<=0||count>output.size())return {{"ok",false},{"error","RustAbiFailure"}};
 output.resize(count);return QJsonDocument::fromJson(output).object();
}
bool RustCoreEngine::nativeTunAvailable(){
#ifdef Q_OS_WIN
 const QDir directory(QCoreApplication::applicationDirPath());
 for(const auto &name:{"swirl-tun-broker.exe","swirl-tun-helper.exe","wintun.dll"})
  if(!QFileInfo(directory.filePath(QString::fromLatin1(name))).isFile())return false;
 return true;
#else
 return false;
#endif
}
QJsonObject RustCoreEngine::tunCommand(const QString &operation){
 return call({{"native_tun_schema",1},{"op",operation},{"request_id",QUuid::createUuid().toString(QUuid::WithoutBraces)},
  {"handle",QString::number(m_handle)},{"engine_epoch",m_engineEpoch}});
}
void RustCoreEngine::updateTunStatus(const QJsonObject &result){
 m_status.tunEnabled=result.value("ok").toBool()&&result.value("state")==QJsonValue("running")
  &&result.value("capture_active").toBool()&&result.value("core_egress_guard_owned").toBool()
  &&result.value("dns_guard_active").toBool();
 if(!m_status.tunEnabled){
  m_status.state=State::Degraded;
  m_status.message=QStringLiteral("原生 TUN 状态尚未确认：")+result.value("last_error").toString(result.value("error").toString(result.value("state").toString("TunStatusUnconfirmed")));
 }
}
bool RustCoreEngine::recoverTunConnection(QString *error){
 const bool closed=m_tunBroker.close(error);
 if((!closed&&m_tunBroker.running())||!m_tunBroker.launch(error))return false;
 m_brokerSession=true;
 const auto result=call({{"native_tun_schema",1},{"op","native_tun_recover"},{"request_id",QUuid::createUuid().toString(QUuid::WithoutBraces)}});
 if(!result.value("ok").toBool()||result.value("state")!=QJsonValue("recovered")||
    !result.value("active_owners").isDouble()||result.value("active_owners").toInteger()!=0){
  *error=QStringLiteral("TUN 恢复仍未确认：")+result.value("error").toString("TunRecoveryStillOwned");return false;
 }
 m_handle=0;m_status.tunEnabled=false;return true;
}
void RustCoreEngine::resetProbeState(){
 m_status.probeRequestRttMs=-1;
 m_probeRequestId=0;m_probeFailureStage.clear();m_probeOutboundConnectMs=m_probeOriginTlsMs=-1;
 m_status.probeFailureCode.clear();
 m_status.nodeBusy=false;m_status.requestState=RequestState::NotTested;m_status.nodeHealth=NodeHealth::Unknown;
 m_status.latencyMs=-1;m_status.responseCode=0;m_status.nodeMessage.clear();
}
void RustCoreEngine::cancelProbe(){
 if(m_handle&&m_probeRequestId)call({{"op","probe_cancel"},{"handle",qint64(m_handle)}});
 resetProbeState();
}
void RustCoreEngine::failProbe(const QString &stage,const QString &code,int httpStatus){
 m_status.probeRequestRttMs=-1;
 m_probeRequestId=0;m_probeFailureStage=stage;m_probeOutboundConnectMs=m_probeOriginTlsMs=-1;
 m_status.probeFailureCode=code;
 m_status.nodeBusy=false;m_status.requestState=RequestState::Failed;
 m_status.nodeHealth=QStringList{"dns","tcp_connect","outbound_handshake","outbound_connect"}.contains(stage)
  ?NodeHealth::Unavailable:NodeHealth::Unknown;
 m_status.latencyMs=-1;m_status.responseCode=httpStatus;
 m_status.nodeMessage=QStringLiteral("Rust HEAD 探测失败（阶段 %1，代码 %2）").arg(stage.isEmpty()?QStringLiteral("unknown"):stage,code);
 if(code=="MissingTarget" || code=="DefaultUnconfigured"){
  m_status.nodeHealth=NodeHealth::Unknown;
  m_status.nodeMessage+=code=="MissingTarget"
   ?QStringLiteral("。当前策略引用的出口已删除或不存在；请到「策略」重新选择出口。")
   :QStringLiteral("。默认策略尚未选择出口；请到「策略」设置默认出口。");
 }
}
void RustCoreEngine::updateProbe(const QJsonObject &probe){
 const auto requestId=probe.value("request_id").toInteger(-1);
 if(requestId<=0){failProbe("probe_status","ProbeStateInvalid");return;}
 if(requestId!=m_probeRequestId){resetProbeState();return;}
 const auto state=probe.value("state").toString();
 if(state=="running")return;
 if(state=="succeeded"){
  const auto metrics=probe.value("metrics").toObject();
  const auto elapsed=metrics.value("response_headers_ms").toInteger(-1);
  const auto rtt=metrics.value("request_rtt_ms").toInteger(-1);
  const auto outbound=metrics.value("outbound_connect_ms").toInteger(-1);
  const auto tlsValue=metrics.value("origin_tls_ms");
  const auto originTls=tlsValue.isNull()?-1:tlsValue.toInteger(-1);
  const auto code=metrics.value("http_status").toInt();
  if(elapsed<0||elapsed>std::numeric_limits<int>::max()||rtt<0||rtt>elapsed||outbound<0||outbound>elapsed||(!tlsValue.isNull()&&originTls<0)||code<200||code>=300){failProbe("probe_status","ProbeMetricsInvalid");return;}
  m_probeRequestId=0;m_probeFailureStage.clear();m_status.nodeBusy=false;
  m_status.probeFailureCode.clear();
  m_probeOutboundConnectMs=outbound;m_probeOriginTlsMs=originTls;
  m_status.requestState=RequestState::Succeeded;m_status.nodeHealth=NodeHealth::Available;
  m_status.latencyMs=int(elapsed);m_status.responseCode=code;
  m_status.probeRequestRttMs=rtt;
  m_status.nodeMessage=QStringLiteral("Rust HEAD 响应首部已接收");return;
 }
 if(state=="failed"){
  const auto failure=probe.value("failure").toObject();
  failProbe(failure.value("stage").toString("probe_status"),failure.value("code").toString("ProbeFailed"),failure.value("http_status").toInt());return;
 }
 if(state=="idle"||state=="cancelled"){resetProbeState();return;}
 failProbe("probe_status","ProbeStateInvalid");
}
void RustCoreEngine::fail(Error error,const QString &reason){cancelProbe();m_status.state=State::Failed;m_status.error=error;m_status.message=reason;m_status.apiHealthy=false;emit diagnostic("SwirlRust","CoreFailure",reason);emit statusChanged();}
void RustCoreEngine::finishUnexpectedTunStop(const QString &failure){
 const auto recoveryError=m_status.message;
 const bool recovered=m_status.state==State::Stopped&&!m_handle&&!m_brokerSession
  &&!m_tunRecoveryRequired&&m_tunRecoveryState==NativeTunRecoveryState::Clear;
 // stop() alone owns the authenticated recovery and marker write. Preserve its
 // handles, process state and ownership result; a failed attempt stays blocked.
 if(!recovered)m_tunRecoveryRequired=true;
 m_status.state=State::Failed;m_status.apiHealthy=false;
 m_status.error=recovered?Error::ApiUnavailable:Error::OwnershipFailed;
 m_status.message=recovered
  ?QStringLiteral("增强模式意外停止。系统网络已恢复，可以重新连接。")
  :QStringLiteral("增强模式意外停止。系统网络恢复尚未确认，连接已暂停；请重试关闭代理或恢复系统网络。");
 const auto detail=failure+(!recovered&&!recoveryError.isEmpty()?QStringLiteral(" ")+recoveryError:QString());
 emit diagnostic("SwirlRust",recovered?"TunFaultRecoveryConfirmed":"TunFaultRecoveryUnconfirmed",detail);
 emit statusChanged();
}
void RustCoreEngine::start(const EngineStartOptions &options){
 if(!m_brokerSession&&!m_tunBroker.running()){
  if(!m_handle)m_tunRecoveryState=nativeTunRecoveryState();
  // Only the current main owner's internal physical-probe grant can admit a
  // fresh worker while its marker is pending. This worker owns no TUN routes
  // and must never clear that marker when it stops. Unknown state stays closed.
  const bool trustedProbe=options.internalProbeListener&&options.internalProbePhysicalEgress&&options.policyDocument.isEmpty();
  m_tunRecoveryRequired=m_tunRecoveryState==NativeTunRecoveryState::Unknown
   ||(m_tunRecoveryState==NativeTunRecoveryState::Pending&&!trustedProbe);
  if(m_tunRecoveryRequired){fail(Error::OwnershipFailed,recoveryRequiredMessage());return;}
 }
 if(!m_handle&&(m_brokerSession||m_tunBroker.running())){
  fail(Error::OwnershipFailed,QStringLiteral("原 TUN 会话的停止或恢复尚未确认，请先重试关闭代理。"));return;
 }
 if(!options.policyDocument.isEmpty()){startV2(options);return;}
 QJsonObject config;const auto reason=configuration(options,&config);
 if(m_handle){
  // A duplicate/queued start must not destroy the valid runtime before the
  // candidate has passed every Rust validation. configure commits atomically,
  // retains established streams and rejects listener changes without rebinding.
  if(!reason.isEmpty()){
   emit diagnostic("SwirlRust","CoreStartRejected",reason);emit statusChanged();return;
  }
  const auto response=call({{"op","configure"},{"handle",qint64(m_handle)},{"config",config}});
  if(!response.value("ok").toBool()){
   emit diagnostic("SwirlRust","CoreStartRejected",response.value("error").toString("RustConfigureFailed"));emit statusChanged();return;
  }
  cancelProbe();m_options=options;
  m_status.mode=options.routingMode;m_status.directSession=options.directSession||options.routingMode=="direct";
  m_status.selectedNodeId=options.selectedNodeId;resetProbeState();refresh();return;
 }
 stop();m_options=options;m_status={};m_status.engineName="Swirl Core Rust";m_status.engineKind="rust";
 if(!reason.isEmpty()){fail(Error::InvalidOptions,reason);return;}
 if(!m_command){
  if(!m_library.load()){fail(Error::MissingExecutable,m_library.errorString());return;}
  m_command=m_library.command();
  emit diagnostic("SwirlRust","LibraryReady",QString::fromUtf8(QJsonDocument(m_library.diagnostics()).toJson(QJsonDocument::Compact)));
 }
 const auto response=call({{"op","start"},{"config",config}});
 if(!response["ok"].toBool()){fail(Error::ConfigurationFailed,response["error"].toString("RustStartFailed"));return;}
 m_reportedForwardingFailures.clear();m_forwardingFailureLimitReported=false;
 m_handle=quint64(response["handle"].toInteger());
 const auto address=response.value("status").toObject().value("address").toString();
 const auto bound=QRegularExpression("\\A127\\.0\\.0\\.1:([1-9][0-9]{0,4})\\z").match(address);
 const auto boundPort=bound.hasMatch()?bound.captured(1).toUInt():0u;
 if(!m_handle||boundPort==0||boundPort>65535||(!options.internalProbeListener&&boundPort!=options.proxyPort)){
  if(m_handle)call({{"op","stop"},{"handle",qint64(m_handle)}});m_handle=0;
  fail(Error::InvalidResponse,QStringLiteral("Rust 未返回与请求匹配的有效回环监听地址；节点检测未启动。"));return;
 }
 m_status.sessionId=QUuid::createUuid().toString(QUuid::WithoutBraces);
 m_status.processId=QCoreApplication::applicationPid();m_status.version="Swirl Core Rust "+m_library.diagnostics().value("package_version").toString();m_status.controlEndpoint="in-process://SwirlRust/v1";
 m_status.mode=options.routingMode;m_status.directSession=options.directSession||options.routingMode=="direct";
 // Keep m_options.proxyPort==0 for internal configure calls: Core compares its
 // original listen request, while snapshots expose the actual owned socket.
 m_status.selectedNodeId=options.selectedNodeId;m_status.proxyPort=int(boundPort);
 m_uptime.start();m_rateClock.start();m_poll.start();refresh();
}
void RustCoreEngine::ingestConfigurationReceipt(const QJsonObject &response){
 auto receipt=response.value("receipt").toObject();if(receipt.isEmpty())receipt=response;
 if(!receipt.value("engine_epoch").isString()||!receipt.value("generation").isString()||
    !receipt.value("applied_revision").isString()||!receipt.value("plan_digest").isString()||!receipt.value("applied_mode").isString())return;
 // A polling snapshot has no command request_id. Keep identity only from a
 // verified receipt for exactly the same runtime version; never invent an ACK
 // or let a later telemetry refresh erase the completed operation identity.
 if(receipt.value("request_id").toString().isEmpty()){
  const auto matches=[&](const QJsonObject &known){
   if(known.value("request_id").toString().isEmpty())return false;
   for(const auto &key:QStringList{"engine_epoch","generation","store_id","applied_revision","plan_digest"})if(known.value(key)!=receipt.value(key))return false;
   return true;
  };
  const auto completed=receipt.value("last_receipt").toObject();
  if(matches(completed))receipt.insert("request_id",completed.value("request_id"));
  else if(matches(m_status.configurationReceipt))receipt.insert("request_id",m_status.configurationReceipt.value("request_id"));
 }
 receipt.remove("last_receipt");
 m_engineEpoch=receipt.value("engine_epoch").toString();m_status.configurationReceipt=receipt;
 if(receipt.value("transaction_state").toString("idle")=="idle"){
  m_status.mode=receipt.value("applied_mode").toString();m_status.directSession=m_status.mode=="direct";
 }
}
void RustCoreEngine::startV2(const EngineStartOptions &options){
 if(m_handle){emit diagnostic("SwirlRust","CoreStartRejected",QStringLiteral("运行中的 V2 策略必须通过配置事务更新。"));emit statusChanged();return;}
 QJsonObject candidate;const auto reason=configurationV2(options,options.policyDocument,&candidate);
 if(!reason.isEmpty()){fail(Error::InvalidOptions,reason);return;}
 if(!m_command){if(!m_library.load()){fail(Error::MissingExecutable,m_library.errorString());return;}m_command=m_library.command();}
 if(!m_library.supportsConfigurationV2()){fail(Error::ConfigurationFailed,QStringLiteral("内核不支持 V2 配置事务，未降级为旧路由语义。"));return;}
 if(options.tunEnabled){
  const auto describeTunFailure=[](const QString &code){
   if(code==QStringLiteral("TunNetworkConflict"))
    return QStringLiteral("检测到其他活动 VPN 或虚拟网卡（如 Clash / Mihomo TUN）正接管系统默认路由，请先关闭其他代理软件的 TUN 模式后再开启（TunNetworkConflict）");
   if(code==QStringLiteral("TunPhysicalNetworkUnavailable"))
    return QStringLiteral("未检测到可用的物理网卡默认路由，请检查 Wi-Fi 或以太网连接（TunPhysicalNetworkUnavailable）");
   if(code==QStringLiteral("TunDnsGuardNotEnforced"))
    return QStringLiteral("Windows Defender 防火墙未生效本地 DNS 保护规则，请确认系统防火墙服务已开启（TunDnsGuardNotEnforced）");
   if(code==QStringLiteral("TunBrokerElevationCancelled"))
    return QStringLiteral("管理员授权已取消，未开启 TUN 模式（TunBrokerElevationCancelled）");
   if(code==QStringLiteral("TunRecoveryRequired"))
    return QStringLiteral("上次 TUN 会话尚未完成网络恢复，请先点击“恢复网络”（TunRecoveryRequired）");
   if(code==QStringLiteral("DnsEncryptedUpstreamRequired"))
    return QStringLiteral("TUN 模式需要加密 DNS（DoH / DoT）（DnsEncryptedUpstreamRequired）");
   return code;
  };
  const auto preflightId=options.configurationRequestId.isEmpty()?QUuid::createUuid().toString(QUuid::WithoutBraces):options.configurationRequestId;
  const auto preflight=call({{"control_schema",2},{"op","validate_configuration_v2"},{"request_id",preflightId},{"candidate",candidate},{"require_start",true},{"native_tun_startup",true}});
  if(!preflight.value("ok").toBool()){fail(Error::ConfigurationFailed,describeTunFailure(preflight.value("error").toString(preflight.value("code").toString("ConfigurationRejected"))));return;}
  QString error;
  if(!nativeTunAvailable()){fail(Error::MissingExecutable,QStringLiteral("TUN 启动组件或驱动缺失，请重新安装完整测试包。"));return;}
  if(!m_tunBroker.launch(&error)){fail(Error::ConfigurationFailed,describeTunFailure(error));return;}
  m_brokerSession=true;
 }
 auto request=QJsonObject{{"control_schema",2},{"op","start_v2"},{"request_id",options.configurationRequestId},
  {"store_id",options.configurationStoreId},{"saved_revision",options.configurationRevision},{"candidate",candidate},
  {"native_tun_startup",options.tunEnabled}};
 if(!options.configurationDigest.isEmpty())request.insert("plan_digest",options.configurationDigest);
 const auto response=call(request);
 if(!response.value("ok").toBool()){if(m_tunBroker.close())m_brokerSession=false;fail(Error::ConfigurationFailed,response.value("error").toString(response.value("code").toString("ConfigurationRejected")));return;}
 bool handleOk=false;const auto handle=response.value("handle").toString().toULongLong(&handleOk);
 const auto address=response.value("status").toObject().value("address").toString();
 const auto bound=QRegularExpression("\\A127\\.0\\.0\\.1:([1-9][0-9]{0,4})\\z").match(address);
 const auto port=bound.hasMatch()?bound.captured(1).toUInt():0u;
 if(!handleOk||handle==0||port==0||port>65535||port!=options.proxyPort){
  if(handleOk&&handle)call({{"op","stop"},{"handle",qint64(handle)}});
  if(m_tunBroker.close())m_brokerSession=false;
  fail(Error::InvalidResponse,QStringLiteral("Rust 未返回有效 V2 运行身份和监听地址。"));return;
 }
 m_options=options;retainPublicNodeIdentities();m_handle=handle;m_v2=true;m_status={};m_status.processAlive=true;m_status.engineName="Swirl Core Rust";m_status.engineKind="rust";
 ingestConfigurationReceipt(response);
 if(m_status.configurationReceipt.isEmpty()||m_status.configurationReceipt.value("applied_revision").toString()!=options.configurationRevision||
    (!options.configurationDigest.isEmpty()&&m_status.configurationReceipt.value("plan_digest").toString()!=options.configurationDigest)){
  stop();fail(Error::InvalidResponse,QStringLiteral("Rust 启动回执与已保存配置不一致；保持断开。"));return;
 }
 if(options.tunEnabled){
  QString markerError;
  if(!setNativeTunRecoveryPending(true,&markerError)){
   stop();fail(Error::ConfigurationFailed,markerError);return;
  }
  m_tunRecoveryState=NativeTunRecoveryState::Pending;
  auto request=QJsonObject{{"native_tun_schema",1},{"op","native_tun_start"},{"request_id",QUuid::createUuid().toString(QUuid::WithoutBraces)},
   {"handle",QString::number(m_handle)},{"engine_epoch",m_engineEpoch},
   {"config",QJsonObject{{"driver_path",QDir(QCoreApplication::applicationDirPath()).filePath("wintun.dll")},
    {"adapter_guid","4f9ba9f8-81ea-4c7c-bcf5-b9e47e4ba3cc"},{"adapter_name","Swirl Native TUN"}}}};
  const auto result=call(request);
  if(!result.value("ok").toBool()){
   const auto rawError=result.value("error").toString("TunStartRejected");
   const auto error=rawError==QStringLiteral("TunNetworkConflict")
    ?QStringLiteral("检测到其他活动 VPN 或虚拟网卡（如 Clash / Mihomo TUN）正接管系统默认路由，请先关闭其他代理软件的 TUN 模式后再开启（TunNetworkConflict）")
    :rawError==QStringLiteral("TunPhysicalNetworkUnavailable")
    ?QStringLiteral("未检测到可用的物理网卡默认路由，请检查 Wi-Fi 或以太网连接（TunPhysicalNetworkUnavailable）")
    :rawError==QStringLiteral("TunDnsGuardNotEnforced")
    ?QStringLiteral("Windows Defender 防火墙未生效本地 DNS 保护规则，请确认系统防火墙服务已开启（TunDnsGuardNotEnforced）")
    :rawError==QStringLiteral("TunRecoveryRequired")
    ?QStringLiteral("上次 TUN 会话尚未完成网络恢复，请先点击“恢复网络”（TunRecoveryRequired）")
    :rawError;
   stop();
   const bool unconfirmed=m_handle||m_brokerSession||m_tunRecoveryRequired;
   if(unconfirmed)m_tunRecoveryRequired=true;
   const auto recovery=unconfirmed?QStringLiteral("；网络恢复未确认：")+m_status.message:QString();
   fail(unconfirmed?Error::OwnershipFailed:Error::ConfigurationFailed,QStringLiteral("原生 TUN 启动未完成：")+error+recovery);return;
  }
 }
 const auto target=options.policyDocument.value("default_policy").toObject().value("target").toObject();
 m_status.selectedNodeId=target.value("kind")==QJsonValue("node")?target.value("id").toString():QString();
 m_status.proxyPort=int(port);m_status.sessionId=QUuid::createUuid().toString(QUuid::WithoutBraces);
 m_status.processId=options.tunEnabled?m_tunBroker.processId():QCoreApplication::applicationPid();m_status.version="Swirl Core Rust "+m_library.diagnostics().value("package_version").toString();
 m_status.controlEndpoint=options.tunEnabled?"local-pipe://SwirlRust/v2":"in-process://SwirlRust/v2";m_uptime.start();m_rateClock.start();m_poll.start();refresh();
}
void RustCoreEngine::retainPublicNodeIdentities(){
 // V2 forwarding owns the immutable compiled secrets in Rust. The Qt worker
 // needs only labels; retaining its startup catalog would keep deleted source
 // documents and credentials alive after the durable revoke barrier.
 QList<ProxyNode> identities;identities.reserve(m_options.nodes.size());
 for(const auto &node:m_options.nodes){ProxyNode identity;identity.id=node.id;identity.name=node.name;identities.append(std::move(identity));}
 m_options.nodes=std::move(identities);m_options.dnsConfig.clear();m_options.customRules.clear();m_options.customGroups.clear();
 m_options.inboundUsername.clear();m_options.inboundPassword.clear();m_options.lanUsername.clear();m_options.lanPassword.clear();m_options.lanConfiguration.clear();
}
void RustCoreEngine::configurationCommand(const QJsonObject &input){
 auto request=input;const auto requestId=request.value("request_id").toString(),op=request.value("op").toString();
 if(!m_command){if(m_library.load())m_command=m_library.command();}
 if(!m_library.supportsConfigurationV2()){
  emit configurationCommandFinished(requestId,{{"ok",false},{"request_id",requestId},{"code","UnsupportedCapability"},{"phase","prepare"}});return;
 }
 if(op!="validate_configuration_v2"){
  if(!m_handle||!m_v2){emit configurationCommandFinished(requestId,{{"ok",false},{"request_id",requestId},{"code","CoreUnavailable"},{"phase","prepare"}});return;}
  request.insert("handle",QString::number(m_handle));request.insert("engine_epoch",m_engineEpoch);
 }
 const auto result=call(request);
 if(result.value("ok").toBool()){
  if(op=="activate_configuration_v2"||op=="rollback_configuration_v2")cancelProbe();
  if(op=="prepare_configuration_v2"){
   m_previousPolicy=m_options.policyDocument;m_preparedPolicy=request.value("candidate").toObject().value("policy").toObject();m_configurationRollback=false;
  }else if(op=="rollback_configuration_v2")m_configurationRollback=true;
  else if(op=="finish_configuration_v2"){
   // Core finish is idempotent. Its duplicate receipt must not replace the
   // already adopted policy with the cleared transaction working copy.
   if(!m_preparedPolicy.isEmpty())m_options.policyDocument=m_configurationRollback?m_previousPolicy:m_preparedPolicy;
   const auto target=m_options.policyDocument.value("default_policy").toObject().value("target").toObject();
   m_status.selectedNodeId=target.value("kind")==QJsonValue("node")?target.value("id").toString():QString();
   m_preparedPolicy={};m_previousPolicy={};m_configurationRollback=false;
  }
  ingestConfigurationReceipt(result);
 }
 emit configurationCommandFinished(requestId,result);emit statusChanged();
}
void RustCoreEngine::lanCommand(const QJsonObject &input){
 const auto requestId=input.value("request_id").toString(),op=input.value("op").toString();
 if(op=="lan_capabilities"){
  // Library/source identity and optional-schema negotiation run on the engine
  // worker even when no policy listener is running. Capability discovery must
  // not require enabling system proxy or starting a network session first.
  const bool loaded=m_library.load();if(loaded)m_command=m_library.command();
  emit lanCommandFinished(requestId,{{"ok",loaded},{"request_id",requestId},{"available",loaded&&m_library.supportsLanProxy()}});
  emit statusChanged();return;
 }
 if(!QStringList{"lan_start","lan_stop","lan_status"}.contains(op)||!m_handle||!m_v2||!m_library.supportsLanProxy()){
  emit lanCommandFinished(requestId,{{"ok",false},{"request_id",requestId},{"code",!m_library.supportsLanProxy()?"UnsupportedCapability":"CoreUnavailable"}});return;
 }
 auto request=input;request.insert("control_schema",2);request.insert("handle",QString::number(m_handle));request.insert("engine_epoch",m_engineEpoch);
 const auto response=call(request);m_lanTracked=true;
 if(response.value("ok").toBool()&&response.value("lan").isObject()){
  m_status.lan=response.value("lan").toObject();m_status.allowLan=m_status.lan.value("running").toBool();
 }
 emit lanCommandFinished(requestId,response);emit statusChanged();
}
void RustCoreEngine::stop(){
 const bool stoppedBroker=m_brokerSession;
 m_poll.stop();cancelProbe();
 if(m_brokerSession&&!m_tunBroker.running()){
  QString error;
  if(!recoverTunConnection(&error)){
   m_status.state=State::Degraded;m_status.apiHealthy=false;m_status.message=error;emit statusChanged();return;
  }
 }
 if(m_handle){
  const auto finalSnapshot=call({{"op","snapshot"},{"handle",qint64(m_handle)}});
  if(finalSnapshot.value("ok").toBool())recordForwardingFailures(finalSnapshot.value("status").toObject());
  const auto stopped=call({{"op","stop"},{"handle",qint64(m_handle)}});
  // Helper Controller::stop first restores its native session. Keep the Core
  // alive on restoration failure; a missing handle is insufficient proof.
  const auto stopError=stopped.value("error").toString();
  if(!stopped.value("ok").toBool()&&(m_brokerSession||stopError!="UnknownHandle")){
   QString recoveryError;
   if(m_brokerSession&&(stopError.startsWith("TunBroker")||stopError=="UnknownHandle")&&recoverTunConnection(&recoveryError))m_handle=0;
   else{
   m_status.state=State::Degraded;m_status.apiHealthy=false;m_status.message=QStringLiteral("内核与网络恢复回执未确认，未声明资源已释放。")+recoveryError;
   emit diagnostic("SwirlRust","StopUnconfirmed",m_status.message);emit statusChanged();return;
   }
  }
  m_handle=0;
  m_status.tunEnabled=false;
 }
 QString brokerError;
 if(!m_tunBroker.close(&brokerError)){
  m_status.state=State::Degraded;m_status.apiHealthy=false;m_status.message=brokerError;
  emit statusChanged();return;
 }
 m_brokerSession=false;
 if(stoppedBroker){
  QString markerError;
  const bool cleared=setNativeTunRecoveryPending(false,&markerError);
  m_tunRecoveryRequired=!cleared;m_tunRecoveryState=cleared?NativeTunRecoveryState::Clear:NativeTunRecoveryState::Unknown;
  if(!cleared)m_status.error=Error::OwnershipFailed;
  m_status.message=cleared?QString():recoveryRequiredMessage()+markerError;
  if(!markerError.isEmpty())emit diagnostic("SwirlRust","TunRecoveryMarkerUnconfirmed",markerError);
 }
 m_v2=false;m_lanTracked=false;m_status.allowLan=false;m_status.lan={{"running",false}};m_engineEpoch.clear();m_status.configurationReceipt={};m_preparedPolicy={};m_previousPolicy={};m_configurationRollback=false;
 m_status.state=m_tunRecoveryRequired?State::Failed:State::Stopped;m_status.processAlive=false;m_status.apiHealthy=false;m_status.nodeBusy=false;m_status.proxyPort=0;m_status.connections.clear();emit statusChanged();
}
void RustCoreEngine::recoverTunNetwork(){
 if(m_handle||m_brokerSession||m_tunBroker.running()){
  emit tunRecoveryFinished(false,QStringLiteral("请先停止当前 Swirl 会话，再恢复网络。"));return;
 }
 QString error;
 const bool recovered=recoverNativeTunForMaintenance(&error)==0;
 m_tunRecoveryState=nativeTunRecoveryState();
 m_tunRecoveryRequired=!recovered||m_tunRecoveryState!=NativeTunRecoveryState::Clear;
 if(m_tunRecoveryRequired){
  fail(Error::OwnershipFailed,QStringLiteral("TUN 网络恢复仍未确认：")+error);
  emit tunRecoveryFinished(false,m_status.message);return;
 }
 m_status={};m_status.message=QStringLiteral("Swirl 的 TUN 网络状态已恢复，可以重新连接。");
 emit statusChanged();emit tunRecoveryFinished(true,m_status.message);
}
void RustCoreEngine::refresh(){
 if(!m_handle)return;
 // A failed one-shot confirmation must not open another elevation request when
 // an explicit refresh arrives after stop() retired the polling timer.
 if(m_brokerSession&&!m_poll.isActive())return;
 const auto response=call({{"op","snapshot"},{"handle",qint64(m_handle)}});
 if(!response["ok"].toBool()){
  if(m_brokerSession&&!m_tunBroker.running()){
   // Commit the once-only decision before failure observers can re-enter. The
   // existing stop path authenticates a fresh broker, requires owners==0, and
   // closes it successfully before it may clear recoveryPending.
   m_poll.stop();
   const auto failure=QStringLiteral("增强模式意外停止，正在确认系统网络恢复。");
   emit diagnostic("SwirlRust","TunBrokerExited",QStringLiteral("The native TUN broker exited before its runtime snapshot could be read."));
   fail(Error::ApiUnavailable,failure);
   stop();finishUnexpectedTunStop(failure);return;
  }
  fail(Error::ApiUnavailable,"Rust 状态读取失败。");return;
 }
 const auto state=response["status"].toObject();const auto elapsed=m_rateClock.restart();
 if(m_v2)ingestConfigurationReceipt(state.value("configuration").toObject());
 recordForwardingFailures(state);
 if(m_v2&&m_lanTracked&&m_library.supportsLanProxy()){
  const auto lan=call({{"control_schema",2},{"op","lan_status"},{"request_id",QUuid::createUuid().toString(QUuid::WithoutBraces)},
    {"handle",QString::number(m_handle)},{"engine_epoch",m_engineEpoch}});
  if(lan.value("ok").toBool()&&lan.value("lan").isObject()){
   m_status.lan=lan.value("lan").toObject();m_status.allowLan=m_status.lan.value("running").toBool();
  }else m_status.lan.insert("health_error","LanStatusUnconfirmed");
 }
 const auto up=state["upload"].toInteger(),down=state["download"].toInteger();
 m_status.uploadRate=elapsed>0?double(up-m_status.uploadTotal)*1000/elapsed:0;m_status.downloadRate=elapsed>0?double(down-m_status.downloadTotal)*1000/elapsed:0;
 m_status.uploadTotal=up;m_status.downloadTotal=down;
 m_status.rustAccepted=state["accepted"].toInteger();m_status.rustFailed=state["failed"].toInteger();
 m_status.rustLastErrorStage=state["last_error_stage"].toString();
 m_status.processAlive=state["running"].toBool();m_status.apiHealthy=m_status.processAlive;
 m_status.state=m_status.processAlive?State::Running:State::Failed;m_status.uptimeSeconds=m_uptime.elapsed()/1000;
 if(m_options.tunEnabled)updateTunStatus(tunCommand("native_tun_status"));
 m_status.connectionsAt=m_status.trafficAt=qMax(QDateTime::currentMSecsSinceEpoch(),m_status.connectionsAt+1);m_status.connections.clear();
 for(const auto &value:state["connections"].toArray()){
  const auto row=value.toObject();const auto node=row["node"].toString(),category=row["category"].toString();
  QString proxyNode;
  if(category=="proxy"){
   const auto named=std::find_if(m_options.nodes.cbegin(),m_options.nodes.cend(),[&](const auto &item){return item.id==node;});
   proxyNode=named==m_options.nodes.cend()?node:named->name;
  }
  const auto route=SwirlRouteObservation::sanitized(row.value("route").toObject());
  auto chain=route.value("group_chain").toStringList();if(!node.isEmpty())chain.append(node);
  m_status.connections.append(QVariantMap{{"id",QString::number(row["id"].toInteger())},{"host",row["host"].toString()},{"port",row["port"].toInt()},
   {"sourceIp",row["source_ip"].toString()},{"sourcePort",row["source_port"].toInt()},{"policy",node},{"nodeChain",chain},{"category",category},{"route",route},
   {"rule",row["matched_rule"].toString()},{"outbound",category.toUpper()},{"proxyNode",proxyNode},{"transportState",row["transport_state"].toString()},
   {"closed",row["ended"].toBool()},{"uploadBytes",row["upload"].toInteger()},{"downloadBytes",row["download"].toInteger()},
   {"time",QDateTime::fromMSecsSinceEpoch(m_status.connectionsAt-row["elapsed_ms"].toInteger()).toString(Qt::ISODateWithMs)},{"process","未知进程"}});
 }
 if(m_probeRequestId){
  const auto result=call({{"op","probe_status"},{"handle",qint64(m_handle)}});
  if(!result.value("ok").toBool()){cancelProbe();failProbe("probe_status",result.value("error").toString("ProbeStatusFailed"));}
  else updateProbe(result.value("probe").toObject());
 }
 emit statusChanged();
}
void RustCoreEngine::recordForwardingFailures(const QJsonObject &state){
 // Fixed vocabularies only: arbitrary FFI strings, targets, names, credentials
 // and OS messages must never become persistent diagnostic text.
 static const QSet<QString> codes{
  "HandshakeTimeout","InboundClosed","InboundAuthentication","InboundReply",
  "UpstreamDnsTimeout","DnsLookupFailed","RouteDnsTimeout","UpstreamTcpTimeout","UpstreamConnectFailed","UpstreamAddressLimit",
  "UpstreamConnectionRefused","UpstreamConnectionReset","UpstreamConnectionAborted","UpstreamNetworkUnreachable","UpstreamHostUnreachable","UpstreamPermissionDenied",
  "UpstreamTlsTimeout","TlsCertificateExpired","TlsCertificateNotValidYet","TlsCertificateNameMismatch","TlsCertificateUnknownIssuer",
  "TlsCertificateRevoked","TlsCertificateInvalid","TlsCertificateMissing","TlsVerificationOrHandshake","TlsHandshakeEof","TlsConnectionReset","TlsConnectionAborted","TlsConnectionRefused","TlsHandshakeIoTimeout","TlsHandshakeBrokenPipe",
  "UpstreamProtocolTimeout","UpstreamAuthentication","UpstreamRejected","UpstreamHeaderTooLarge","VmessHandshakeWrite","VlessHandshakeWrite","TrojanHandshakeWrite",
  "StreamIo","StreamConnectionReset","StreamConnectionAborted","StreamUnexpectedEof","StreamTimedOut","StreamBrokenPipe","StreamInvalidData","StreamWriteZero","StreamPermissionDenied",
  "InitialWriteTimeout","InitialWrite","WebSocketUpgradeTimeout","WebSocketUpgradeRead","WebSocketUpgradeRejected","RouteRejected"
 };
 static const QSet<QString> stages{"dns","tcp_connect","tls_handshake","quic_handshake","quic_tls_handshake","http_obfs","protocol_handshake","stream_io","inbound","protocol_authentication","http3_handshake","udp_relay","reality_handshake","websocket_upgrade","initial_write","routing","unknown"};
 for(const auto &value:state.value("connections").toArray()){
  const auto row=value.toObject();const auto error=row.value("error").toString();const auto id=row.value("id").toInteger();
  if(error.isEmpty()||id<=0||m_reportedForwardingFailures.contains(quint64(id)))continue;
  if(m_reportedForwardingFailures.size()>=256){
   if(!m_forwardingFailureLimitReported){m_forwardingFailureLimitReported=true;emit diagnostic("SwirlRust","ForwardingFailureLimit","本次连接会话已记录 256 个转发失败；后续事件未逐条记录，请重新连接后复现一次并导出报告。");}
   return;
  }
  m_reportedForwardingFailures.insert(quint64(id));
  const auto code=codes.contains(error)?error:QStringLiteral("UnclassifiedForwardingError");
  const auto rawStage=row.value("failure_stage").toString();const auto stage=stages.contains(rawStage)?rawStage:QStringLiteral("unknown");
  const auto node=row.value("node").toString();const auto reference=node.isEmpty()?QStringLiteral("none"):QString::fromLatin1(QCryptographicHash::hash(node.toUtf8(),QCryptographicHash::Sha256).toHex().left(12));
  emit diagnostic("SwirlRust","ForwardingFailed",QStringLiteral("连接 #%1 · 节点 #%2 · %3 · %4；仅记录观察到的失败，不能据此判定是节点、目标服务还是本机代理造成。").arg(id).arg(reference,stage,code));
 }
}
void RustCoreEngine::selectNode(const QString &id){
 if(m_v2){emit diagnostic("SwirlRust","SelectionUnsupported",QStringLiteral("V2 出口必须通过配置事务修改。"));return;}
 if(!m_handle)return;cancelProbe();auto options=m_options;options.selectedNodeId=id;options.directSession=false;
 if(options.routingMode=="direct"){
  // Validate the selected node independently of the current DIRECT route.
  // The installed route and its explicit DIRECT status remain unchanged.
  auto candidate=options;candidate.routingMode="global";QJsonObject node;
   const auto reason=configuration(candidate,&node);if(!reason.isEmpty()){emit diagnostic("SwirlRust","SelectionUnsupported",reason);emit statusChanged();return;}
 }
  QJsonObject config;const auto reason=configuration(options,&config);if(!reason.isEmpty()){emit diagnostic("SwirlRust","SelectionUnsupported",reason);emit statusChanged();return;}
 const auto result=call({{"op","configure"},{"handle",qint64(m_handle)},{"config",config}});
  if(!result["ok"].toBool()){emit diagnostic("SwirlRust","SelectionFailed",result["error"].toString());emit statusChanged();return;}
 m_options=options;m_status.selectedNodeId=id;m_status.directSession=options.directSession||options.routingMode=="direct";
 m_status.requestState=RequestState::NotTested;m_status.nodeHealth=NodeHealth::Unknown;
 m_status.latencyMs=-1;m_status.responseCode=0;m_status.nodeMessage.clear();refresh();
}
void RustCoreEngine::setRoutingMode(const QString &mode){
 if(m_v2){emit diagnostic("SwirlRust","RoutingUnsupported",QStringLiteral("V2 模式必须通过配置事务修改。"));return;}
 if(!m_handle)return;cancelProbe();auto options=m_options;options.routingMode=mode;options.directSession=mode=="direct";QJsonObject config;const auto reason=configuration(options,&config);
 if(!reason.isEmpty()){emit diagnostic("SwirlRust","RoutingUnsupported",reason);emit statusChanged();return;}
 const auto result=call({{"op","configure"},{"handle",qint64(m_handle)},{"config",config}});
 if(!result["ok"].toBool()){emit diagnostic("SwirlRust","RoutingFailed",result["error"].toString());emit statusChanged();return;}
 m_options=options;m_status.mode=mode;m_status.directSession=options.directSession||mode=="direct";refresh();
}
void RustCoreEngine::probeNodeTagged(const QUrl &url,quint64 tag){
 if(!m_status.apiHealthy||m_status.nodeBusy){emit probeRequestRejected(tag,m_status.nodeBusy?QStringLiteral("probe-busy"):QStringLiteral("core-unavailable"));return;}
 m_status.probeRequestTag=tag;probeNode(url);
}
void RustCoreEngine::probeNode(const QUrl &url){
 if(!m_handle||m_probeRequestId)return;
 const auto text=url.toString(QUrl::FullyEncoded);
 if(text.size()>2048||!url.isValid()||!QStringList{"http","https"}.contains(url.scheme())||url.host().isEmpty()||!url.userInfo().isEmpty()||url.hasFragment()){
  failProbe("input","ProbeUrlInvalid");emit statusChanged();return;
 }
 resetProbeState();
 QJsonObject request{{"op","probe_start"},{"handle",qint64(m_handle)},{"url",text},{"timeout_ms",8000}};
 if(m_options.internalProbePhysicalEgress)request.insert("physical_egress",true);
 const auto response=call(request);
 if(!response.value("ok").toBool()){
  failProbe("probe_start",response.value("error").toString("ProbeStartFailed"));emit statusChanged();return;
 }
 const auto probe=response.value("probe").toObject();const auto requestId=probe.value("request_id").toInteger(-1);
 if(requestId<=0||probe.value("state").toString()!="running"){
  failProbe("probe_start","ProbeStateInvalid");emit statusChanged();return;
 }
 m_probeRequestId=requestId;m_status.nodeBusy=true;m_status.requestState=RequestState::InProgress;
 m_status.nodeHealth=NodeHealth::Checking;emit statusChanged();
}

bool RustCoreEngine::probeNodes(const QStringList &ids,const QUrl &url,QString *error){
 if(!m_handle){if(error)*error=QStringLiteral("CoreStopped");return false;}
 const auto text=url.toString(QUrl::FullyEncoded);
 if(text.size()>2048||!url.isValid()||!QStringList{"http","https"}.contains(url.scheme())||url.host().isEmpty()||!url.userInfo().isEmpty()||url.hasFragment()){
  if(error)*error=QStringLiteral("ProbeUrlInvalid");return false;
 }
 QJsonArray nodes;for(const auto &id:ids){const auto trimmed=id.trimmed();if(!trimmed.isEmpty())nodes.append(trimmed);}
 if(nodes.isEmpty()){if(error)*error=QStringLiteral("ProbeNodesEmpty");return false;}
 // One bounded concurrent sweep inside the already-running core. Nothing is
 // selected and no per-node engine is created.
 const auto response=call({{"op","probe_nodes"},{"handle",qint64(m_handle)},{"nodes",nodes},
   {"url",text},{"timeout_ms",8000},{"concurrency",64},{"physical_egress",m_options.internalProbePhysicalEgress}});
 if(!response.value("ok").toBool()){
  if(error)*error=response.value("error").toString("ProbeNodesFailed");return false;
 }
 return true;
}

QJsonObject RustCoreEngine::probeNodesStatus(){
 if(!m_handle)return {};
 return call({{"op","probe_nodes_status"},{"handle",qint64(m_handle)}});
}

void RustCoreEngine::cancelProbeNodes(){
 if(m_handle)call({{"op","probe_nodes_cancel"},{"handle",qint64(m_handle)}});
}
