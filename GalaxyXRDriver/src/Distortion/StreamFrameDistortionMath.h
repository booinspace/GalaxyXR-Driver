#pragma once

#include "../Config/Config.h"
#include <algorithm>

namespace gxr::stream_distortion {

// non uniform catmull rom style hermite interpolation through sorted knots,
// flat outside the knot range
inline double EvaluateDistortionCurve(const std::vector<StreamFrameDistortionPoint> &points, double r){
	if(points.empty()){
		return 1.0;
	}
	if(points.size() == 1 || r <= points.front().r){
		return r <= points.front().r ? points.front().scale : points.back().scale;
	}
	if(r >= points.back().r){
		return points.back().scale;
	}
	size_t i = 0;
	while(i + 2 < points.size() && r > points[i + 1].r){
		i++;
	}
	double r0 = points[i].r, r1 = points[i + 1].r;
	double v0 = points[i].scale, v1 = points[i + 1].scale;
	double h = r1 - r0;
	if(h <= 0){
		return v0;
	}
	// one sided or centered finite difference tangents
	double m0, m1;
	if(i == 0){
		m0 = (v1 - v0) / h;
	}else{
		double hr = points[i + 1].r - points[i - 1].r;
		m0 = hr > 0 ? (points[i + 1].scale - points[i - 1].scale) / hr : 0;
	}
	if(i + 2 >= points.size()){
		m1 = (v1 - v0) / h;
	}else{
		double hr = points[i + 2].r - points[i].r;
		m1 = hr > 0 ? (points[i + 2].scale - points[i].scale) / hr : 0;
	}
	double t = (r - r0) / h;
	double t2 = t * t, t3 = t2 * t;
	return (2 * t3 - 3 * t2 + 1) * v0 + (t3 - 2 * t2 + t) * h * m0
		+ (-2 * t3 + 3 * t2) * v1 + (t3 - t2) * h * m1;
}

// resolve the curve to use for a given eye (0/1, or -1 when not per eye) and
// axis (0 horizontal / 1 vertical, or -1 when not per axis). a missing named
// curve falls back to the base curve.
struct EffectiveCurve{
	double k1 = 0;
	double k2 = 0;
	const std::vector<StreamFrameDistortionPoint>* points = nullptr;
};
inline EffectiveCurve ResolveCurve(const StreamFrameConfig &config, int eye, int axis, int seg = -1){
	EffectiveCurve result;
	result.k1 = config.k1;
	result.k2 = config.k2;
	result.points = &config.distortion.points;
	auto tryKey = [&](const std::string &tryName){
		auto found = config.distortion.curves.find(tryName);
		if(found != config.distortion.curves.end()){
			result.k1 = found->second.k1;
			result.k2 = found->second.k2;
			result.points = &found->second.points;
			return true;
		}
		return false;
	};
	// segment curves ("left#0"..) fall back to the plain per-eye curve,
	// which falls back to the base — a missing segment shows the radial
	// curve there instead of identity
	if(seg >= 0 && eye >= 0){
		if(tryKey(std::string(eye == 0 ? "left" : "right") + "#" + std::to_string(seg))){
			return result;
		}
	}
	std::string key = "";
	if(eye >= 0 && axis >= 0){
		key = std::string(eye == 0 ? "left" : "right") + (axis == 0 ? "Horizontal" : "Vertical");
	}else if(eye >= 0){
		key = eye == 0 ? "left" : "right";
	}else if(axis >= 0){
		key = axis == 0 ? "horizontal" : "vertical";
	}
	if(!key.empty()){
		tryKey(key);
	}
	return result;
}

// clamp the configured segment count: any 2..32 row count is valid (per
// band layouts flatten into arbitrary max counts); outside that = radial
inline int EffectiveSegments(const StreamFrameConfig &config){
	int segs = config.distortion.segments;
	if(segs < 2 || segs > 32){
		return 1;
	}
	return segs;
}

// Catmull-Rom weight for the 4 taps around a sample position
inline void CatmullRomWeights(double t, double w[4]){
	double t2 = t * t, t3 = t2 * t;
	w[0] = 0.5 * (-t3 + 2.0 * t2 - t);
	w[1] = 0.5 * (3.0 * t3 - 5.0 * t2 + 2.0);
	w[2] = 0.5 * (-3.0 * t3 + 4.0 * t2 + t);
	w[3] = 0.5 * (t3 - t2);
}

// bicubic (Catmull-Rom, clamped edges) upsample of one eye's control lattice
// into the dense texture; identity (zeros) when the lattice is unusable
inline void UpsampleDisplacement(const std::vector<double> &lattice, int cols, int rows,
	double gain, int size, std::vector<float> &out){
	out.assign((size_t)size * size * 2, 0.0f);
	if(cols < 2 || rows < 2 || lattice.size() != (size_t)cols * rows * 2){
		return;
	}
	auto at = [&](int c, int r, int k){
		if(c < 0){ c = 0; }
		if(c > cols - 1){ c = cols - 1; }
		if(r < 0){ r = 0; }
		if(r > rows - 1){ r = rows - 1; }
		return lattice[((size_t)r * cols + c) * 2 + k];
	};
	for(int y = 0; y < size; y++){
		// texel centers map onto the lattice so that texel 0 = knot 0 and
		// texel size-1 = knot rows-1 (the shader samples with uv * (1 -
		// 1/size) + 0.5/size to hit centers exactly)
		double fy = (double)y / (size - 1) * (rows - 1);
		int r0 = (int)fy;
		if(r0 > rows - 2){ r0 = rows - 2; }
		double ty = fy - r0;
		double wy[4];
		CatmullRomWeights(ty, wy);
		for(int x = 0; x < size; x++){
			double fx = (double)x / (size - 1) * (cols - 1);
			int c0 = (int)fx;
			if(c0 > cols - 2){ c0 = cols - 2; }
			double tx = fx - c0;
			double wx[4];
			CatmullRomWeights(tx, wx);
			for(int k = 0; k < 2; k++){
				double acc = 0.0;
				for(int j = 0; j < 4; j++){
					double rowAcc = 0.0;
					for(int i = 0; i < 4; i++){
						rowAcc += wx[i] * at(c0 - 1 + i, r0 - 1 + j, k);
					}
					acc += wy[j] * rowAcc;
				}
				out[((size_t)y * size + x) * 2 + k] = (float)(acc * gain);
			}
		}
	}
}

} // namespace gxr::stream_distortion
