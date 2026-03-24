#ifndef LLM_WORKLOAD_GENERATOR_H
#define LLM_WORKLOAD_GENERATOR_H

#include <string>
#include <vector>
#include <fstream>
#include <cmath>
#include <iostream>
#include <algorithm>
#include <stdexcept>

namespace SSD_Components
{
    // LLM model specifications
    struct LLM_Model_Spec {
        std::string name;
        unsigned long long size_bytes;      // Total model size in bytes
        unsigned int num_layers;            // Number of transformer layers
        unsigned int hidden_dim;            // Hidden dimension size
        unsigned int num_heads;             // [New] Number of attention heads
        unsigned int intermediate_dim;      // [New] FFN intermediate dimension
        unsigned long long weights_per_layer; // Bytes per layer

        // Popular models (INT8 quantization)
        static LLM_Model_Spec Llama2_7B() {
            // Hidden: 4096, Heads: 32, Inter: 11008
            return {"Llama2-7B", 7ULL * 1024 * 1024 * 1024, 32, 4096, 32, 11008,
                    (7ULL * 1024 * 1024 * 1024) / 32};
        }

        static LLM_Model_Spec Llama2_13B() {
            // Hidden: 5120, Heads: 40, Inter: 13824
            return {"Llama2-13B", 13ULL * 1024 * 1024 * 1024, 40, 5120, 40, 13824,
                    (13ULL * 1024 * 1024 * 1024) / 40};
        }

        static LLM_Model_Spec Llama2_70B() {
            // Hidden: 8192, Heads: 64 (GQA), Inter: 28672
            return {"Llama2-70B", 70ULL * 1024 * 1024 * 1024, 80, 8192, 64, 28672,
                    (70ULL * 1024 * 1024 * 1024) / 80};
        }

        static LLM_Model_Spec OPT_6_7B() {
            // Hidden: 4096, Heads: 32, Inter: 16384 (4*h)
            return {"OPT-6.7B", 7ULL * 1024 * 1024 * 1024, 32, 4096, 32, 16384,
                    (7ULL * 1024 * 1024 * 1024) / 32};
        }
    };

    // Offload mode for LLM inference
    enum class OffloadMode {
        WEIGHT_ONLY,    // Normal read: SSD reads weights to host, host does GEMV (trace type "1")
        WEIGHT_COMPUTE  // IFP GEMV: SSD reads weights AND computes dot-product in-flash (trace type "2")
    };

    // Inference configuration
    struct LLM_Inference_Config {
        unsigned int num_tokens_to_generate;  // e.g., 10000
        unsigned int prefill_length;          // Initial prompt length (default: 512)
        unsigned int batch_size;              // Always 1 for edge inference
        double compute_time_per_token_us;     // [For Weight-Only] Fixed host delay
        double host_tflops;                   // [New] Host compute performance (FP16 TFLOPS)
        double pcie_bandwidth_gbps;
        OffloadMode offload_mode;             // Weight-only or weight+compute

        LLM_Inference_Config() :
            num_tokens_to_generate(10000),
            prefill_length(512),
            batch_size(1),
            compute_time_per_token_us(1000.0),
            host_tflops(100.0),               // Default: 100 TFLOPS
            pcie_bandwidth_gbps(8.0),        // Default: PCIe Gen4 x4
            offload_mode(OffloadMode::WEIGHT_ONLY)
        {}

        // [New] Calculate latency based on TFLOPS
        double calculate_compute_latency_us(unsigned long long flops) const {
            // TFLOPS = 1e12 ops/sec
            // Latency (us) = flops / (TFLOPS * 1e6)
            // Efficiency factor included (e.g., 0.7)
            double efficiency = 0.7;
            return (double)flops / (host_tflops * 1e6 * efficiency);
        }
        
        // (선택) 데이터 전송 시간 계산
        double calculate_transfer_latency_us(unsigned long long bytes) const {
            return (double)bytes / (pcie_bandwidth_gbps * 1e3); // GB/s -> B/us 변환 근사
        }
    };

    class LLM_Workload_Generator
    {
    private:
        LLM_Model_Spec model;
        LLM_Inference_Config config;
        unsigned long long ssd_capacity_bytes;
        unsigned int page_size_bytes;
        unsigned int pages_per_block;

        // Weight placement tracking
        struct WeightBlock {
            unsigned long long lba_start;
            unsigned long long lba_end;
            unsigned int layer_id;
            std::string matrix_name; // "Q_proj", "K_proj", "V_proj", "O_proj", "FFN1", "FFN2"
        };

        std::vector<WeightBlock> weight_blocks;

    public:
        LLM_Workload_Generator(
            const LLM_Model_Spec& model_spec,
            const LLM_Inference_Config& inference_config,
            unsigned long long ssd_capacity,
            unsigned int page_size,
            unsigned int pages_per_blk
        ) : model(model_spec),
            config(inference_config),
            ssd_capacity_bytes(ssd_capacity),
            page_size_bytes(page_size),
            pages_per_block(pages_per_blk)
        {
            generate_weight_layout();
        }

        // Generate weight placement layout
        void generate_weight_layout() {
            weight_blocks.clear();

            unsigned long long current_lba = 0;
            unsigned long long sectors_per_page = page_size_bytes / 512;

            // Each transformer layer has 6 main weight matrices:
            // Q_proj, K_proj, V_proj, O_proj (attention), FFN1, FFN2 (feed-forward)
            std::vector<std::string> matrix_names = {
                "Q_proj", "K_proj", "V_proj", "O_proj", "FFN1", "FFN2"
            };

            for (unsigned int layer = 0; layer < model.num_layers; layer++) {
                unsigned long long layer_weight_bytes = model.weights_per_layer;
                unsigned long long matrix_weight_bytes = layer_weight_bytes / matrix_names.size();

                for (const auto& matrix_name : matrix_names) {
                    WeightBlock wb;
                    wb.lba_start = current_lba;
                    wb.lba_end = current_lba + (matrix_weight_bytes / 512) - 1;
                    wb.layer_id = layer;
                    wb.matrix_name = matrix_name;

                    weight_blocks.push_back(wb);
                    current_lba = wb.lba_end + 1;
                }
            }

            std::cout << "Generated weight layout for " << model.name << std::endl;
            std::cout << "Total weight blocks: " << weight_blocks.size() << std::endl;
            std::cout << "Total LBA range: 0 to " << current_lba << std::endl;
        }

        // Generate trace file for decode phase (token-by-token generation)
        void generate_decode_trace(const std::string& output_file) {
            std::ofstream trace(output_file);
            if (!trace.is_open()) {
                throw std::runtime_error("Cannot open trace file: " + output_file);
            }

            // Type code: "1" for normal read, "2" for IFP GEMV
            std::string type_code = (config.offload_mode == OffloadMode::WEIGHT_COMPUTE) ? "2" : "1";

            unsigned long long timestamp_us = 0;
            unsigned int device_id = 0;

            // Decode phase: Generate tokens one by one
            for (unsigned int token = 0; token < config.num_tokens_to_generate; token++) {
                // Each token generation reads ALL weight matrices sequentially
                for (const auto& wb : weight_blocks) {
                    unsigned long long lba = wb.lba_start;
                    unsigned long long remaining_sectors = wb.lba_end - wb.lba_start + 1;

                    // Read the entire weight matrix in page-sized chunks
                    while (remaining_sectors > 0) {
                        unsigned long long sectors_to_read = std::min(
                            remaining_sectors,
                            (unsigned long long)(page_size_bytes / 512)
                        );

                        trace << timestamp_us << " "
                              << device_id << " "
                              << lba << " "
                              << sectors_to_read << " "
                              << type_code << std::endl;

                        lba += sectors_to_read;
                        remaining_sectors -= sectors_to_read;

                        // Small delay between page reads (flash read latency ~30us)
                        timestamp_us += 30;
                    }
                }

                // Host-side compute gap: only for weight-only mode.
                // In weight+compute (IFP) mode, GEMV is done on-chip (ifpDotProductLatency),
                // so no host compute delay between tokens.
                if (config.offload_mode == OffloadMode::WEIGHT_ONLY) {
                    timestamp_us += (unsigned long long)config.compute_time_per_token_us;
                }

                // Progress indicator
                if ((token + 1) % 1000 == 0) {
                    std::cout << "Generated trace for " << (token + 1)
                              << " tokens (time: " << (timestamp_us / 1000000.0)
                              << " seconds)" << std::endl;
                }
            }

            trace.close();
            std::cout << "Trace generation complete: " << output_file << std::endl;
            std::cout << "Total simulation time: " << (timestamp_us / 1000000.0)
                      << " seconds" << std::endl;
        }

        // Generate mixed prefill + decode trace (more realistic)
        void generate_full_inference_trace(const std::string& output_file) {
            std::ofstream trace(output_file);
            if (!trace.is_open()) {
                throw std::runtime_error("Cannot open trace file: " + output_file);
            }

            // Type code: "1" for normal read, "2" for IFP GEMV
            std::string type_code = (config.offload_mode == OffloadMode::WEIGHT_COMPUTE) ? "2" : "1";

            unsigned long long timestamp_us = 0;
            unsigned int device_id = 0;

            // Phase 1: Prefill (process initial prompt)
            // In prefill, KV cache is being built, so we have matrix-matrix ops
            // Still need to read all weights, but compute time is longer
            // Prefill always uses normal reads (type "1") regardless of offload mode
            for (const auto& wb : weight_blocks) {
                unsigned long long lba = wb.lba_start;
                unsigned long long remaining_sectors = wb.lba_end - wb.lba_start + 1;

                while (remaining_sectors > 0) {
                    unsigned long long sectors_to_read = std::min(
                        remaining_sectors,
                        (unsigned long long)(page_size_bytes / 512)
                    );

                    trace << timestamp_us << " " << device_id << " "
                          << lba << " " << sectors_to_read << " 1" << std::endl;

                    lba += sectors_to_read;
                    remaining_sectors -= sectors_to_read;
                    timestamp_us += 30;
                }
            }

            // Prefill compute time (longer than decode) -- always present
            timestamp_us += (unsigned long long)(config.compute_time_per_token_us * config.prefill_length * 0.5);

            // Phase 2: Decode -- uses offload mode type code
            for (unsigned int token = 0; token < config.num_tokens_to_generate; token++) {
                for (const auto& wb : weight_blocks) {
                    unsigned long long lba = wb.lba_start;
                    unsigned long long remaining_sectors = wb.lba_end - wb.lba_start + 1;

                    while (remaining_sectors > 0) {
                        unsigned long long sectors_to_read = std::min(
                            remaining_sectors,
                            (unsigned long long)(page_size_bytes / 512)
                        );

                        trace << timestamp_us << " " << device_id << " "
                              << lba << " " << sectors_to_read << " " << type_code << std::endl;

                        lba += sectors_to_read;
                        remaining_sectors -= sectors_to_read;
                        timestamp_us += 30;
                    }
                }

                if (config.offload_mode == OffloadMode::WEIGHT_ONLY) {
                    timestamp_us += (unsigned long long)config.compute_time_per_token_us;
                }

                if ((token + 1) % 1000 == 0) {
                    std::cout << "Generated trace for " << (token + 1) << " tokens" << std::endl;
                }
            }

            trace.close();
            std::cout << "Full inference trace complete: " << output_file << std::endl;
        }

        // Generate single-iteration trace (EFFICIENT - for use with Relay_Count)
        void generate_single_iteration_trace(const std::string& output_file) {
            std::ofstream trace(output_file);
            if (!trace.is_open()) {
                throw std::runtime_error("Cannot open trace file: " + output_file);
            }

            // Type code: "1" for normal read, "2" for IFP GEMV
            std::string type_code = (config.offload_mode == OffloadMode::WEIGHT_COMPUTE) ? "2" : "1";

            unsigned long long timestamp_us = 0;
            unsigned int device_id = 0;
            
            // Assume current sequence length is prefill length + 1 (start of decode)
            // For more accurate growing latency, full decode trace is required.
            unsigned int current_seq_len = config.prefill_length + 1;

            // Single iteration: Read ALL weight matrices once
            for (const auto& wb : weight_blocks) {
                unsigned long long lba = wb.lba_start;
                unsigned long long remaining_sectors = wb.lba_end - wb.lba_start + 1;

                // Read the entire weight matrix in page-sized chunks
                while (remaining_sectors > 0) {
                    unsigned long long sectors_to_read = std::min(
                        remaining_sectors,
                        (unsigned long long)(page_size_bytes / 512)
                    );

                    // Format: timestamp device_id lba size read(1)
                    trace << timestamp_us << " "
                          << device_id << " "
                          << lba << " "
                          << sectors_to_read << " "
                          << type_code << std::endl;

                    lba += sectors_to_read;
                    remaining_sectors -= sectors_to_read;

                    // Small delay between page reads (flash read latency ~30us)
                    timestamp_us += 30;
                }
                
                // [New] Inject Host Compute & Transfer Latency for IFP Mode
                if (config.offload_mode == OffloadMode::WEIGHT_COMPUTE) {
                    unsigned long long flops = 0;
                    unsigned long long transfer_bytes = 0; // Bytes to transfer SSD -> Host

                    // FP16 size = 2 bytes
                    unsigned int bytes_per_elem = 2; 

                    if (wb.matrix_name == "Q_proj" || wb.matrix_name == "K_proj" || wb.matrix_name == "V_proj") {
                        // Result: Hidden Dimension vector (per head, but aggregated)
                        transfer_bytes = model.hidden_dim * bytes_per_elem;

                        if (wb.matrix_name == "V_proj") {
                            // After collecting Q, K, V: Host calculates Attention
                            // FLOPs approx: 4 * Hidden * SeqLen
                            flops = 4ULL * model.hidden_dim * current_seq_len;
                        }
                    } 
                    else if (wb.matrix_name == "O_proj") {
                        // Result: Hidden Dimension vector
                        transfer_bytes = model.hidden_dim * bytes_per_elem;
                        // Host: Residual Add + Norm
                        flops = 4ULL * model.hidden_dim;
                    }
                    else if (wb.matrix_name == "FFN1") {
                        // FFN Expansion (Gate/Up): Result is Intermediate Dim
                        transfer_bytes = model.intermediate_dim * bytes_per_elem;
                        // Host: Activation (SiLU)
                        flops = 2ULL * model.intermediate_dim; 
                    }
                    else if (wb.matrix_name == "FFN2") {
                        // FFN Reduction (Down): Result is Hidden Dim
                        transfer_bytes = model.hidden_dim * bytes_per_elem;
                        // Host: Residual Add + Norm
                        flops = 4ULL * model.hidden_dim;
                    }

                    // Apply Latency (Transfer + Compute)
                    double total_latency = 0.0;
                    if (transfer_bytes > 0) {
                        total_latency += config.calculate_transfer_latency_us(transfer_bytes);
                    }
                    if (flops > 0) {
                        total_latency += config.calculate_compute_latency_us(flops);
                    }
                    
                    if (total_latency > 0) {
                        timestamp_us += (unsigned long long)std::ceil(total_latency);
                    }
                }
            } // End of weight_blocks loop

            // Host-side compute gap: only for weight-only mode.
            if (config.offload_mode == OffloadMode::WEIGHT_ONLY) {
                timestamp_us += (unsigned long long)config.compute_time_per_token_us;
            }

            trace.close();

            std::cout << "Single-iteration trace complete: " << output_file << std::endl;
            std::cout << "Iteration duration: " << (timestamp_us / 1000.0) << " ms" << std::endl;
            std::cout << "\nTo simulate " << config.num_tokens_to_generate << " tokens:" << std::endl;
            std::cout << "  Set <Relay_Count>" << config.num_tokens_to_generate
                      << "</Relay_Count> in workload XML" << std::endl;
            std::cout << "  Total simulation time: "
                      << (timestamp_us * config.num_tokens_to_generate / 1000000.0)
                      << " seconds" << std::endl;

            // Calculate file size savings
            unsigned long long full_trace_lines = weight_blocks.size() * 100 * config.num_tokens_to_generate; // approximate
            unsigned long long compact_trace_lines = weight_blocks.size() * 100; // approximate
            std::cout << "  File size: ~" << (compact_trace_lines * 30 / (1024.0 * 1024.0))
                      << " MB (vs ~" << (full_trace_lines * 30 / (1024.0 * 1024.0 * 1024.0))
                      << " GB for full trace)" << std::endl;
        }

        // Get statistics about the workload
        void print_workload_stats() {
            std::cout << "\n=== LLM Workload Statistics ===" << std::endl;
            std::cout << "Model: " << model.name << std::endl;
            std::cout << "Total size: " << (model.size_bytes / (1024.0 * 1024 * 1024)) << " GB" << std::endl;
            std::cout << "Layers: " << model.num_layers << std::endl;
            std::cout << "Weight blocks: " << weight_blocks.size() << std::endl;

            unsigned long long total_reads_per_token = 0;
            for (const auto& wb : weight_blocks) {
                total_reads_per_token += (wb.lba_end - wb.lba_start + 1);
            }

            std::cout << "Reads per token: " << total_reads_per_token << " sectors ("
                      << (total_reads_per_token * 512.0 / (1024 * 1024 * 1024)) << " GB)" << std::endl;
            std::cout << "Total reads for " << config.num_tokens_to_generate << " tokens: "
                      << (total_reads_per_token * config.num_tokens_to_generate * 512.0 / (1024.0 * 1024 * 1024 * 1024))
                      << " TB" << std::endl;

            // Calculate average reads per block over the campaign
            unsigned long long total_lba_space = weight_blocks.back().lba_end + 1;
            unsigned long long sectors_per_block = (pages_per_block * page_size_bytes) / 512;
            unsigned long long num_blocks = (total_lba_space + sectors_per_block - 1) / sectors_per_block;

            double avg_reads_per_block = (double)(total_reads_per_token * config.num_tokens_to_generate) / num_blocks;

            std::cout << "Estimated blocks used: " << num_blocks << std::endl;
            std::cout << "Average reads per block: " << avg_reads_per_block << std::endl;
            std::cout << "================================\n" << std::endl;
        }
    };
}

#endif // LLM_WORKLOAD_GENERATOR_H
