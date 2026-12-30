// SPDX-License-Identifier: MIT
#include "NetworkClasses.h"

#define LOG(format, ...) IOLog("Gts7lNetwork: " format "\n", ##__VA_ARGS__)

OSDefineMetaClassAndStructors(IONetworkController, IOService)
OSDefineMetaClassAndStructors(IOEthernetController, IONetworkController)
OSDefineMetaClassAndStructors(IONetworkInterface, IOService)
OSDefineMetaClassAndStructors(IOEthernetInterface, IONetworkInterface)
OSDefineMetaClassAndStructors(IONetworkStack, IOService)
OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient)

IOReturn IONetworkStack::newUserClient(task_t task, void *security, UInt32 type, OSDictionary *, IOUserClient **client) {
  auto *opened = new IONetworkStackUserClient;
  if (!opened) return kIOReturnNoMemory;
  if (!opened->initWithTask(task, security, type) || !opened->attach(this)) {
    opened->release();
    return kIOReturnError;
  }
  *client = opened;
  return kIOReturnSuccess;
}

IOReturn IONetworkStackUserClient::clientClose() { return terminate() ? kIOReturnSuccess : kIOReturnError; }

// configd 用它给没有编号的接口编号。这里的接口出现时已经有名字，只需要确认编号一致
IOReturn IONetworkStackUserClient::setProperties(OSObject *properties) {
  if (clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) return kIOReturnNotPrivileged;
  auto *request = OSDynamicCast(OSDictionary, properties);
  auto *unit = request ? OSDynamicCast(OSNumber, request->getObject("IOInterfaceUnit")) : nullptr;
  LOG("configd names an interface: unit %d", unit ? static_cast<int>(unit->unsigned32BitValue()) : -1);
  if (!unit) return kIOReturnBadArgument;
  return unit->unsigned32BitValue() == 0 ? kIOReturnSuccess : kIOReturnUnsupported;
}

// 由 Gts7lPlatform 在 bsd_init 里调用
extern "C" void gts7l_network_start(void) {
  auto *stack = new IONetworkStack;
  if (stack && stack->init() && stack->attach(IOService::getResourceService())) stack->registerService();
  else LOG("the network stack was not published");
  OSSafeReleaseNULL(stack);
}
