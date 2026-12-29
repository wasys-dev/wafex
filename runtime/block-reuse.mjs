// SPDX-License-Identifier: MIT
import {createBoundedModuleReuse} from './bounded-module-reuse.mjs';
import {createBoundedInstanceReuse} from './instance-reuse.mjs';

// One factory invocation per bound host. Never share imports or instances
// across hosts. The caller publishes only after installing a callable slot.
export function createBlockReuse({memory, table, runtime, general, tailChaining,
  boundInstantiator, instantiate, validate, allowInstanceReuse = false,
  maxIdleInstances = 256, resetMIC = false, protectRepeatModules = false}) {
  const modules = createBoundedModuleReuse({protectRepeatModules});
  const instances = allowInstanceReuse ? createBoundedInstanceReuse({
    maxEntries: maxIdleInstances,
    boundTailTable: resetMIC === true && tailChaining && table instanceof WebAssembly.Table &&
      Object.getOwnPropertyDescriptor(runtime, '__indirect_function_table')?.value === table,
    resetMIC: resetMIC === true && general && boundInstantiator &&
      memory instanceof WebAssembly.Memory,
  }) : null;
  return {
    prepare(bytes) {
      const ticket = modules.lookup(bytes);
      const compiled = ticket.module ?? modules.construct(ticket, bytes);
      validate(compiled);
      const instance = instances
        ? instances.acquire(compiled, ticket.bytes ?? bytes,
          typeof SharedArrayBuffer !== 'undefined' && memory.buffer instanceof SharedArrayBuffer,
          instantiate, Boolean(ticket.bytes))
        : instantiate(compiled);
      return {compiled, instance, ticket};
    },
    publish(block) {
      const {ticket, compiled} = block;
      block.ticket = null;
      if (!ticket.module) modules.publish(ticket, compiled);
    },
    release({compiled, instance}) {
      instances?.release(compiled, instance);
    },
    clear() {
      instances?.clear();
      modules.clear();
    },
    stats() {
      return {
        boundedModuleReuse: modules.snapshot(),
        ...(instances ? {instanceReuse: instances.snapshot()} : {}),
      };
    },
  };
}
