// 系统按名字查找的网络服务。名字和继承关系与苹果的 IONetworkingFamily、IO80211Family 相同，实现是自己的：
// 苹果的内核没有后者，而这些类的虚函数表没有公开，不能在它上面继承
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

class IONetworkController : public IOService { OSDeclareDefaultStructors(IONetworkController) };
class IOEthernetController : public IONetworkController { OSDeclareDefaultStructors(IOEthernetController) };
class IONetworkInterface : public IOService { OSDeclareDefaultStructors(IONetworkInterface) };
class IOEthernetInterface : public IONetworkInterface { OSDeclareDefaultStructors(IOEthernetInterface) };

// configd 在它出现之后才宣布有哪些网络接口，“关于本机”等页面要等这个消息，所以没有网卡时也要有
class IONetworkStack : public IOService {
  OSDeclareDefaultStructors(IONetworkStack)
public:
  IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **client) override;
};
class IONetworkStackUserClient : public IOUserClient {
  OSDeclareDefaultStructors(IONetworkStackUserClient)
public:
  IOReturn clientClose() override;
  IOReturn setProperties(OSObject *properties) override;
};
