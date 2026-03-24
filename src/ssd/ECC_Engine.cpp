#include "ECC_Engine.h"
#include <cmath>
#include <algorithm>

namespace SSD_Components
{
	ECC_Engine::ECC_Engine(double epsilon, double alpha, double k,
		double beta, double m, double n,
		double gamma, double p, double q,
		unsigned int page_size_bytes,
		unsigned int offchip_cap, unsigned int offchip_cw_bytes,
		sim_time_type offchip_decode_lat, sim_time_type offchip_retry_lat, unsigned int offchip_max_retries,
		unsigned int onchip_cap, unsigned int onchip_cw_bytes,
		sim_time_type onchip_decode_lat, sim_time_type onchip_retry_lat, unsigned int onchip_max_retries,
		double error_reduction_rate,
		double fixed_rber, int fixed_retry_count, bool use_binomial, unsigned int seed)
		: epsilon(epsilon), alpha(alpha), k_coeff(k),
		beta(beta), m_coeff(m), n_coeff(n),
		gamma(gamma), p_coeff(p), q_coeff(q),
		page_size_bytes(page_size_bytes),
		offchip_cap(offchip_cap), offchip_cw_bytes(offchip_cw_bytes),
		offchip_decode_lat(offchip_decode_lat), offchip_retry_lat(offchip_retry_lat), offchip_max_retries(offchip_max_retries),
		onchip_cap(onchip_cap), onchip_cw_bytes(onchip_cw_bytes),
		onchip_decode_lat(onchip_decode_lat), onchip_retry_lat(onchip_retry_lat), onchip_max_retries(onchip_max_retries),
		error_reduction_rate(error_reduction_rate),
		fixed_rber(fixed_rber), fixed_retry_count(fixed_retry_count),
		use_binomial(use_binomial), rng(seed)
	{
	}

	double ECC_Engine::Calculate_RBER(unsigned int pe_cycles, double retention_time_hours, double avg_reads_per_page)
	{
		double rber = epsilon
			+ alpha * pow((double)pe_cycles, k_coeff)
			+ beta * pow((double)pe_cycles, m_coeff) * pow(retention_time_hours, n_coeff)
			+ gamma * pow((double)pe_cycles, p_coeff) * pow(avg_reads_per_page, q_coeff);
		return rber;
	}

	int ECC_Engine::Sample_max_codeword_errors(double rber, unsigned int cw_bits, unsigned int num_cw)
	{
		if (use_binomial) {
			std::binomial_distribution<int> dist(cw_bits, rber);
			int max_errors = 0;
			for (unsigned int i = 0; i < num_cw; i++) {
				int errors = dist(rng);
				if (errors > max_errors) max_errors = errors;
			}
			return max_errors;
		} else {
			return (int)std::round(rber * cw_bits);
		}
	}

	ECC_Result ECC_Engine::Attempt_correction_internal(double rber, unsigned int cap,
		unsigned int cw_bits, unsigned int num_cw, unsigned int max_retries, bool force_success)
	{
		int max_errors = Sample_max_codeword_errors(rber, cw_bits, num_cw);

		// First-pass hard decode
		if (max_errors <= (int)cap) {
			return {0, true};
		}

		// Soft-decode retries: each retry reduces error count by error_reduction_rate
		double current_errors = (double)max_errors;
		for (unsigned int retry = 1; retry <= max_retries; retry++) {
			current_errors *= error_reduction_rate;
			if (current_errors <= (double)cap) {
				return {(int)retry, true};
			}
		}

		// Still uncorrectable
		if (force_success) {
			// Off-chip ECC always succeeds: cap at max_retries
			return {(int)max_retries, true};
		}
		return {-1, false};
	}

	ECC_Result ECC_Engine::Attempt_onchip_correction(unsigned int pe_cycles, double retention_time_hours, double avg_reads_per_page)
	{
		// Fixed retry count override (bypass model entirely)
		if (fixed_retry_count >= 0) {
			int retries = std::min(fixed_retry_count, (int)onchip_max_retries);
			bool success = (fixed_retry_count <= (int)onchip_max_retries);
			return {retries, success};
		}

		double rber = (fixed_rber > 0.0) ? fixed_rber
			: Calculate_RBER(pe_cycles, retention_time_hours, avg_reads_per_page);

		unsigned int cw_bits = onchip_cw_bytes * 8;
		unsigned int num_cw = (page_size_bytes + onchip_cw_bytes - 1) / onchip_cw_bytes;

		return Attempt_correction_internal(rber, onchip_cap, cw_bits, num_cw, onchip_max_retries, false);
	}

	ECC_Result ECC_Engine::Attempt_offchip_correction(unsigned int pe_cycles, double retention_time_hours, double avg_reads_per_page)
	{
		// Fixed retry count override (bypass model entirely)
		if (fixed_retry_count >= 0) {
			int retries = std::min(fixed_retry_count, (int)offchip_max_retries);
			return {retries, true}; // off-chip always succeeds
		}

		double rber = (fixed_rber > 0.0) ? fixed_rber
			: Calculate_RBER(pe_cycles, retention_time_hours, avg_reads_per_page);

		unsigned int cw_bits = offchip_cw_bytes * 8;
		unsigned int num_cw = (page_size_bytes + offchip_cw_bytes - 1) / offchip_cw_bytes;

		// force_success=true: off-chip ECC always succeeds
		return Attempt_correction_internal(rber, offchip_cap, cw_bits, num_cw, offchip_max_retries, true);
	}

	int ECC_Engine::Attempt_correction(unsigned int pe_cycles, double retention_time_hours, double avg_reads_per_page)
	{
		ECC_Result r = Attempt_offchip_correction(pe_cycles, retention_time_hours, avg_reads_per_page);
		return r.retry_count;
	}

	sim_time_type ECC_Engine::Get_onchip_retry_latency(int retry_count)
	{
		if (retry_count <= 0) return 0;
		return onchip_retry_lat * (sim_time_type)retry_count;
	}

	sim_time_type ECC_Engine::Get_offchip_ECC_latency(int retry_count)
	{
		if (retry_count < 0) {
			// Uncorrectable — charged all retries (should not happen: off-chip always succeeds)
			return offchip_decode_lat + offchip_retry_lat * (sim_time_type)offchip_max_retries;
		}
		return offchip_decode_lat + offchip_retry_lat * (sim_time_type)retry_count;
	}

	sim_time_type ECC_Engine::Get_ECC_latency(int retry_count)
	{
		return Get_offchip_ECC_latency(retry_count);
	}

	sim_time_type ECC_Engine::Get_IFP_offchip_fallback_latency(sim_time_type ctrl_gemv_lat)
	{
		// All on-chip retries exhausted + off-chip decode + controller GEMV
		return onchip_retry_lat * (sim_time_type)onchip_max_retries
			+ offchip_decode_lat
			+ ctrl_gemv_lat;
	}

	unsigned int ECC_Engine::Get_onchip_max_retries() const
	{
		return onchip_max_retries;
	}

	unsigned int ECC_Engine::Get_offchip_max_retries() const
	{
		return offchip_max_retries;
	}
}
