// SPDX-License-Identifier: MIT
import {createBoundedModuleReuse} from './bounded-module-reuse.mjs';
import {createBoundedInstanceReuse} from './instance-reuse.mjs';

// One factory invocation per bound host. Never share imports or instances
// across hosts. The caller publishes only after installing a callable slot.
export function createBlockReuse({memory, table, runtime, general, tailChaining,
  boundInstantiator, instantiate, validate, allowInstanceReuse = false,
  maxIdleInstances = 256, resetMIC = false, protectRepeatModules = false,
  reuseBurstInstances = false}) {
  const modules = createBoundedModuleReuse({protectRepeatModules});
  const instances = allowInstanceReuse ? createBoundedInstanceReuse({
    maxEntries: maxIdleInstances,
    reuseBurstInstances,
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
      // The block identity is the lease for this checkout. A late release
      // of an older block cannot return an instance now used by a new block.
      const block = {compiled, instance:null, ticket};
      block.instance = instances
        ? instances.acquire(compiled, ticket.bytes ?? bytes,
          typeof SharedArrayBuffer !== 'undefined' && memory.buffer instanceof SharedArrayBuffer,
          instantiate, Boolean(ticket.bytes), reuseBurstInstances === true ? block : null)
        : instantiate(compiled);
      return block;
    },
    publish(block) {
      const {ticket, compiled} = block;
      block.ticket = null;
      if (!ticket.module) modules.publish(ticket, compiled);
    },
    release(block) {
      instances?.release(block.compiled, block.instance, reuseBurstInstances === true ? block : null);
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
