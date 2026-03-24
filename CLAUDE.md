# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

MQSim-JW is a C++ discrete-event SSD simulator (based on the FAST 2018 MQSim paper) extended with power-law RBER modeling, ECC engine, read-reclaim, and IFP (In-Flash Processing) support. It models NVMe and SATA SSDs with realistic flash memory behavior.

## Build and Run

```bash
make              # Build (g++, C++11, -O3 -g). Output: ./mqsim
make llm_trace_gen # Build LLM trace generator (standalone, has its own main)
make clean        # Clean build artifacts (removes build/ dir and binaries)

# Run simulation
./mqsim -i <device_config.xml> -w <workload_config.xml> [-o <output_path>]

# Example
./mqsim -i configs/device/ssdconfig.xml -w configs/workload/trace_llm.xml
```

Output XML files are written to the workload file's directory by default. The program waits for keypress after completion (`cin.get()` in `src/main.cpp:335`) — comment it out for batch/automated runs.

There is no automated test suite. Testing is done by running simulations with specific workload configs and checking output XML for expected statistics.

## Repository Structure

```
src/              Source code (DO NOT restructure)
build/            Generated build artifacts (object files, gitignored)
configs/          All configuration files
  device/         SSD device configs (geometry, timing, ECC, GC thresholds)
  workload/       Workload definitions (synthetic + trace-based)
  fast18/         Historical FAST'18 experiment configs
traces/           I/O trace files
  llm/            LLM model traces (gitignored, regenerate with tools/)
  benchmarks/     Standard benchmark traces (tpcc, wsrch, gemv)
  realtraces/     Real block I/O traces
tools/            Scripts and utilities
  analysis/       Result parsing and analysis (Python)
  plotting/       Visualization scripts (Python)
  automation/     Batch execution scripts (Shell)
  examples/       Usage examples
results/          Raw experimental data
docs/             Consolidated documentation
  features/       Feature docs (ECC, read-reclaim)
  experiments/    Experiment summaries
  plans/          Project plans
  references/     Academic papers
archive/          Obsolete session logs and superseded docs
```

## Architecture

### Simulation Flow

```
Host_Interface → Data_Cache_Manager → FTL (Address Mapping + Block Manager + GC/WL) → TSU → NVM_PHY → Flash Chips
```

All components inherit from `Sim_Object` and interact through the discrete-event `Engine` (singleton). Events are managed in a red-black tree ordered by simulation time.

### Source Layout (`src/`)

- **`sim/`** - Simulation engine: `Engine` (singleton), `EventTree` (red-black tree), `Sim_Object` (base class), `Sim_Event`
- **`exec/`** - Configuration and orchestration: `SSD_Device` wires up all components; parameter sets (`Device_Parameter_Set`, `Flash_Parameter_Set`, etc.) deserialize from XML. Also contains `LLM_Trace_Generator.cpp` and `LLM_Workload_Generator.h` (standalone trace generator built separately)
- **`host/`** - Host-side: `IO_Flow_Synthetic`, `IO_Flow_Trace_Based`, PCIe/SATA interfaces
- **`ssd/`** - SSD controller (largest module):
  - `FTL.cpp` - Flash Translation Layer coordinator; instantiates and wires ECC, IFP, address mapping, GC/WL, and TSU
  - `Address_Mapping_Unit_Page_Level.cpp` - LHA→PPA translation (~111KB, the largest file)
  - `Flash_Block_Manager.cpp` - Block allocation, validity tracking, read/erase counts
  - `GC_and_WL_Unit_Page_Level.cpp` - Garbage collection, wear leveling, **read-reclaim**
  - `TSU_OutofOrder.cpp` / `TSU_FLIN.cpp` / `TSU_Priority_OutOfOrder.cpp` - Transaction scheduling
  - `Data_Cache_Manager_Flash_Advanced.cpp` - DRAM cache management
  - `Host_Interface_NVMe.cpp` / `Host_Interface_SATA.cpp` - Device-side host interface
  - `ECC_Engine.cpp` - Power-law RBER model with soft-decode retries
  - `IFP_Aggregation_Unit.cpp` - In-Flash Processing aggregation (controller-level or chip-level)
  - `NVM_Transaction_Flash_IFP.h` - IFP transaction type (extends `NVM_Transaction_Flash`)
- **`nvm_chip/flash_memory/`** - Flash hierarchy: Chip → Die → Plane → Block → Page
- **`utils/`** - XML parsing (rapidxml), random generators, helper functions

### Key Extension Points

The codebase uses base class + derived class patterns for extensibility:
- `Address_Mapping_Unit_Base` → `Page_Level` (also supports Hybrid)
- `GC_and_WL_Unit_Base` → `Page_Level`
- `Host_Interface_Base` → `NVMe` / `SATA`
- `TSU_Base` → `OutofOrder` / `FLIN` / `Priority_OutOfOrder`
- `Data_Cache_Manager_Base` → `Flash_Simple` / `Flash_Advanced`

### RBER / ECC / Read-Reclaim

The ECC engine (`src/ssd/ECC_Engine.cpp`) uses a **hardcoded** power-law RBER model instantiated in `FTL.cpp:34`:

```
RBER = ε + α(PE^k) + β(PE^m)(t^n) + γ(PE^p)(r^q)
```
where PE = P/E cycles, t = retention time (hours), r = avg reads per page. Coefficients are hardcoded constants; only `ECC_Correction_Capability`, `IFP_ECC_Decode_Latency`, and `IFP_ECC_Max_Retries` come from XML config.

`ECC_Engine::Attempt_correction()` returns retry count (0 = first-pass success, -1 = uncorrectable). `Get_ECC_latency(retry_count)` returns total decode latency in nanoseconds.

Note: `Flash_Parameter_Set` also has `ECC_Base_RBER`, `ECC_Read_Count_Factor`, etc. fields (legacy/alternative linear model) that are **not** used by the current `ECC_Engine` instantiation.

Read-reclaim in `GC_and_WL_Unit_Page_Level` triggers block migration when `block.Read_count` exceeds `Flash_Parameter_Set::Read_Reclaim_Threshold`. Block metadata tracks `Read_count`, `Erase_count`, and `First_write_time`.

### IFP (In-Flash Processing)

Enabled via `Flash_Parameter_Set::IFP_Enabled`. `IFP_Aggregation_Unit` supports two modes (`IFP_Aggregation_Mode`): 0 = controller-level, 1 = chip-level. IFP transactions use `NVM_Transaction_Flash_IFP`, which extends `NVM_Transaction_Flash`.

### Configuration

- **Device config** (`configs/device/*.xml`): SSD geometry (channels, chips, dies, planes, blocks, pages), flash timing, cache size, GC thresholds, wear-leveling settings, ECC/IFP parameters
- **Workload config** (`configs/workload/*.xml`): I/O scenarios within `<MQSim_IO_Scenarios>`. Multiple `<IO_Scenario>` tags run sequentially; each produces a separate output XML. Each scenario can have up to 8 flows (synthetic or trace-based).
- **Trace format**: `arrival_time device_num LBA size_sectors type` (type: 0=write, 1=read). Time unit configurable via `<Time_Unit>` (PICOSECOND, NANOSECOND, MICROSECOND).

## Project Organization

- Store project knowledge in `docs/` — reference with `@docs/filename.md` when needed
- Save planning results in `docs/plans/`
- Tools and scripts go in `tools/` organized by purpose
- Experiment results go in `results/` organized by experiment
