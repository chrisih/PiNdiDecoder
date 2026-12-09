#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <mutex>
#include <ostream>
#include <vector>

// Collects millisecond samples for one reporting interval and summarizes them.
class LatencyStats {
	std::mutex mutex;
	std::vector<double> samples;
public:
	struct Summary { size_t count=0; double p50=0, p95=0, max=0; };
	void add(double ms) {
		std::lock_guard<std::mutex> lock(mutex);
		if(samples.size()<4096) samples.push_back(ms);
	}
	Summary take() {
		std::vector<double> values;
		{
			std::lock_guard<std::mutex> lock(mutex);
			values.swap(samples);
		}
		Summary result;
		result.count=values.size();
		if(values.empty()) return result;
		const auto at=[&](double quantile) {
			const auto index=std::min(values.size()-1,static_cast<size_t>(quantile*(values.size()-1)+0.5));
			std::nth_element(values.begin(),values.begin()+index,values.end());
			return values[index];
		};
		result.p50=at(0.50);
		result.p95=at(0.95);
		result.max=*std::max_element(values.begin(),values.end());
		return result;
	}
	static void print(std::ostream& out,const char* name,const Summary& summary) {
		if(!summary.count) return;
		const auto round=[](double value){return std::round(value*10)/10;};
		out<<' '<<name<<"_p50_ms="<<round(summary.p50)
		   <<' '<<name<<"_p95_ms="<<round(summary.p95)
		   <<' '<<name<<"_max_ms="<<round(summary.max);
	}
};
