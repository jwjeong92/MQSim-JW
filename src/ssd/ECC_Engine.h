#ifndef ECC_ENGINE_H
#define ECC_ENGINE_H

#include <random>
#include "../sim/Sim_Defs.h"

namespace SSD_Components
{
	struct ECC_Result {
		int retry_count;      // 0=first-pass success, >0=retries needed, -1=uncorrectable
		bool on_chip_success; // true if ECC resolved it (false only when on-chip exhausted)
	};

	class ECC_Engine
	{
	public:
		// Power-law RBER model:
		//   RBER = epsilon + alpha*(pe^k) + beta*(pe^m)*(ret_hrs^n) + gamma*(pe^p)*(reads^q)
		//
		// Off-chip ECC specs (controller-side, for normal reads and IFP fallback)
		// On-chip ECC specs  (in-flash chip, for IFP first-pass + retries)
		//
		// error_reduction_rate: per-retry error count multiplier (default 0.5)
		//   i.e. errors_after_k_retries = initial_errors * pow(rate, k)
		//
		// fixed_rber:        if > 0, skip power-law and use this RBER directly
		// fixed_retry_count: if >= 0, skip ECC model and return this many retries
		// use_binomial:      if true, sample error count per codeword via Binomial(cw_bits, rber)
		// seed:              RNG seed for binomial sampling
		ECC_Engine(double epsilon, double alpha, double k,
			double beta, double m, double n,
			double gamma, double p, double q,
			unsigned int page_size_bytes,
			// off-chip ECC
			unsigned int offchip_cap, unsigned int offchip_cw_bytes,
			sim_time_type offchip_decode_lat, sim_time_type offchip_retry_lat, unsigned int offchip_max_retries,
			// on-chip ECC
			unsigned int onchip_cap, unsigned int onchip_cw_bytes,
			sim_time_type onchip_decode_lat, sim_time_type onchip_retry_lat, unsigned int onchip_max_retries,
			double error_reduction_rate,
			double fixed_rber, int fixed_retry_count, bool use_binomial, unsigned int seed);

		// IFP path: try on-chip ECC (inside flash chip).
		// Returns ECC_Result. If on_chip_success=false, caller must use fallback path.
		ECC_Result Attempt_onchip_correction(unsigned int pe_cycles, double retention_time_hours, double avg_reads_per_page);

		// Normal read path (also IFP fallback): off-chip ECC at the controller.
		// Always succeeds (on_chip_success always true); caps retry_count at max_retries.
		ECC_Result Attempt_offchip_correction(unsigned int pe_cycles, double retention_time_hours, double avg_reads_per_page);

		// Legacy interface: equivalent to Attempt_offchip_correction, returns retry_count.
		int Attempt_correction(unsigned int pe_cycles, double retention_time_hours, double avg_reads_per_page);

		// On-chip retry latency: retry_count * onchip_retry_lat (0 if retry_count <= 0)
		sim_time_type Get_onchip_retry_latency(int retry_count);

		// Off-chip ECC latency: offchip_decode_lat + retry_count * offchip_retry_lat
		sim_time_type Get_offchip_ECC_latency(int retry_count);

		// Legacy interface: equivalent to Get_offchip_ECC_latency
		sim_time_type Get_ECC_latency(int retry_count);

		// Total latency when IFP falls back to off-chip:
		//   onchip_max_retries * onchip_retry_lat + offchip_decode_lat + ctrl_gemv_lat
		sim_time_type Get_IFP_offchip_fallback_latency(sim_time_type ctrl_gemv_lat);

		unsigned int Get_onchip_max_retries() const;
		unsigned int Get_offchip_max_retries() const;

	private:
		// Power-law RBER model coefficients
		double epsilon;
		double alpha, k_coeff;  // wear-out
		double beta, m_coeff, n_coeff;   // retention loss
		double gamma, p_coeff, q_coeff;  // read disturb

		unsigned int page_size_bytes;

		// Off-chip ECC (controller)
		unsigned int offchip_cap;         // max correctable errors per codeword
		unsigned int offchip_cw_bytes;    // codeword size in bytes
		sim_time_type offchip_decode_lat; // single decode latency (ns)
		sim_time_type offchip_retry_lat;  // per-retry additional latency (ns)
		unsigned int offchip_max_retries;

		// On-chip ECC (inside flash die)
		unsigned int onchip_cap;
		unsigned int onchip_cw_bytes;
		sim_time_type onchip_decode_lat;
		sim_time_type onchip_retry_lat;
		unsigned int onchip_max_retries;

		double error_reduction_rate; // fraction by which errors reduce per retry
		double fixed_rber;           // >0: bypass power-law model
		int fixed_retry_count;       // >=0: bypass ECC model entirely
		bool use_binomial;
		std::mt19937 rng;

		double Calculate_RBER(unsigned int pe_cycles, double retention_time_hours, double avg_reads_per_page);

		// Sample max errors across num_cw codewords (each cw_bits wide at given rber).
		// use_binomial=true: samples Binomial(cw_bits, rber) for each codeword, returns max.
		// use_binomial=false: returns round(rber * cw_bits) deterministically.
		int Sample_max_codeword_errors(double rber, unsigned int cw_bits, unsigned int num_cw);

		// Core retry logic shared by on-chip and off-chip paths.
		// force_success: if true and still uncorrectable after max_retries, cap at max_retries.
		ECC_Result Attempt_correction_internal(double rber, unsigned int cap, unsigned int cw_bits,
			unsigned int num_cw, unsigned int max_retries, bool force_success);
	};
}

#endif // !ECC_ENGINE_H
