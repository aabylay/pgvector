#include "postgres.h"

#include <float.h>
#include <limits.h>
#include <math.h>

#include "access/genam.h"
#include "fmgr.h"
#include "ivfrqres.h"
#include "miscadmin.h"
#include "utils/memutils.h"
#include "utils/relcache.h"

#if PG_VERSION_NUM >= 160000
#include "varatt.h"
#endif

static void
InitCenters(Relation index, IvfrqresVectorArray samples, IvfrqresVectorArray centers, float *lowerBound)
{
	FmgrInfo   *procinfo;
	Oid			collation;
	float	   *weight = palloc_array_checked(float, samples->length);
	int			numCenters = centers->capacity;
	int			numSamples = samples->length;

	procinfo = index_getprocinfo(index, 1, IVFRQRES_KMEANS_DISTANCE_PROC);
	collation = index->rd_indcollation[0];

	IvfrqresVectorArrayAdd(centers, IvfrqresVectorArrayGet(samples, pg_prng_uint32(&pg_global_prng_state) % samples->length));

	for (int i = 0; i < numSamples; i++)
		weight[i] = FLT_MAX;

	for (int i = 0; i < numCenters; i++)
	{
		int			j;
		double		sum;
		double		choice;

		CHECK_FOR_INTERRUPTS();

		sum = 0.0;

		for (j = 0; j < numSamples; j++)
		{
			Datum		vec = PointerGetDatum(IvfrqresVectorArrayGet(samples, j));
			double		distance;

			distance = DatumGetFloat8(FunctionCall2Coll(procinfo, collation, vec, PointerGetDatum(IvfrqresVectorArrayGet(centers, i))));

			lowerBound[(Size) j * numCenters + i] = distance;

			distance *= distance;

			if (distance < weight[j])
				weight[j] = distance;

			sum += weight[j];
		}

		if (i + 1 == numCenters)
			break;

		choice = sum * pg_prng_double(&pg_global_prng_state);
		for (j = 0; j < numSamples - 1; j++)
		{
			choice -= weight[j];
			if (choice <= 0)
				break;
		}

		IvfrqresVectorArrayAdd(centers, IvfrqresVectorArrayGet(samples, j));
	}

	pfree(weight);
}

static void
NormCenters(const IvfrqresTypeInfo *typeInfo, Oid collation, IvfrqresVectorArray centers, int dimensions)
{
	MemoryContext normCtx = AllocSetContextCreate(CurrentMemoryContext,
												  "Ivfrqres norm temporary context",
												  ALLOCSET_DEFAULT_SIZES);

	IvfrqresNormVectors(typeInfo, collation, centers, dimensions, normCtx);
	MemoryContextDelete(normCtx);
}

static void
RandomCenters(Relation index, IvfrqresVectorArray centers, int dimensions, const IvfrqresTypeInfo *typeInfo)
{
	FmgrInfo   *normprocinfo = IvfrqresOptionalProcInfo(index, IVFRQRES_KMEANS_NORM_PROC);
	Oid			collation = index->rd_indcollation[0];
	float	   *x = palloc_array_checked(float, dimensions);

	while (centers->length < centers->capacity)
	{
		Pointer		center = IvfrqresVectorArrayGet(centers, centers->length++);

		for (int i = 0; i < dimensions; i++)
			x[i] = (float) pg_prng_double(&pg_global_prng_state);

		typeInfo->updateCenter(center, dimensions, x);
	}

	if (normprocinfo != NULL)
		NormCenters(typeInfo, collation, centers, dimensions);
}

static void
ComputeNewCenters(IvfrqresVectorArray samples, int dimensions, float *agg, IvfrqresVectorArray newCenters, IvfrqresVectorArray prevCenters, int *centerCounts, int *closestCenters, FmgrInfo *normprocinfo, Oid collation, const IvfrqresTypeInfo *typeInfo)
{
	int			numCenters = newCenters->length;
	int			numSamples = samples->length;

	for (int i = 0; i < numCenters; i++)
	{
		float	   *x = agg + ((Size) i * dimensions);

		for (int j = 0; j < dimensions; j++)
			x[j] = 0.0;

		centerCounts[i] = 0;
	}

	for (int i = 0; i < numSamples; i++)
	{
		int			closestCenter = closestCenters[i];
		float	   *x = agg + ((Size) closestCenter * dimensions);

		typeInfo->sumCenter(IvfrqresVectorArrayGet(samples, i), dimensions, x);
		centerCounts[closestCenter]++;
	}

	for (int i = 0; i < numCenters; i++)
	{
		float	   *x = agg + ((Size) i * dimensions);

		if (centerCounts[i] > 0)
		{
			for (int j = 0; j < dimensions; j++)
			{
				if (isinf(x[j]))
					x[j] = x[j] > 0 ? FLT_MAX : -FLT_MAX;
			}

			for (int j = 0; j < dimensions; j++)
				x[j] /= centerCounts[i];
		}
		else
		{
			for (int j = 0; j < dimensions; j++)
				x[j] = pg_prng_double(&pg_global_prng_state);
		}

		typeInfo->updateCenter(IvfrqresVectorArrayGet(newCenters, i), dimensions, x);
	}

	if (normprocinfo != NULL)
	{
		NormCenters(typeInfo, collation, newCenters, dimensions);

		for (int i = 0; i < numCenters; i++)
		{
			if (!IvfrqresCheckNorm(normprocinfo, collation, PointerGetDatum(IvfrqresVectorArrayGet(newCenters, i))))
				IvfrqresVectorArraySet(newCenters, i, IvfrqresVectorArrayGet(prevCenters, i));
		}
	}
}

static void
ElkanKmeans(Relation index, IvfrqresVectorArray samples, IvfrqresVectorArray centers, int dimensions, const IvfrqresTypeInfo *typeInfo, Size memoryUsed)
{
	FmgrInfo   *procinfo;
	FmgrInfo   *normprocinfo;
	Oid			collation;
	int			numCenters = centers->capacity;
	int			numSamples = samples->length;
	IvfrqresVectorArray newCenters;
	float	   *agg;
	int		   *centerCounts;
	int		   *closestCenters;
	float	   *lowerBound;
	float	   *upperBound;
	float	   *s;
	float	   *halfcdist;
	float	   *newcdist;

	Size		newCentersSize = IVFRQRES_VECTOR_ARRAY_SIZE(numCenters, centers->itemsize);
	Size		aggSize = mul_size(sizeof(float), mul_size(numCenters, dimensions));
	Size		centerCountsSize = mul_size(sizeof(int), numCenters);
	Size		closestCentersSize = mul_size(sizeof(int), numSamples);
	Size		lowerBoundSize = mul_size(sizeof(float), mul_size(numSamples, numCenters));
	Size		upperBoundSize = mul_size(sizeof(float), numSamples);
	Size		sSize = mul_size(sizeof(float), numCenters);
	Size		halfcdistSize = mul_size(sizeof(float), mul_size(numCenters, numCenters));
	Size		newcdistSize = mul_size(sizeof(float), numCenters);

	Size		totalSize = memoryUsed;

	totalSize = add_size(totalSize, newCentersSize);
	totalSize = add_size(totalSize, aggSize);
	totalSize = add_size(totalSize, centerCountsSize);
	totalSize = add_size(totalSize, closestCentersSize);
	totalSize = add_size(totalSize, lowerBoundSize);
	totalSize = add_size(totalSize, upperBoundSize);
	totalSize = add_size(totalSize, sSize);
	totalSize = add_size(totalSize, halfcdistSize);
	totalSize = add_size(totalSize, newcdistSize);

	IvfrqresCheckMemoryUsage(totalSize);

	if (numCenters > INT_MAX / numCenters)
		elog(ERROR, "Indexing overflow detected. Please report a bug.");

	procinfo = index_getprocinfo(index, 1, IVFRQRES_KMEANS_DISTANCE_PROC);
	normprocinfo = IvfrqresOptionalProcInfo(index, IVFRQRES_KMEANS_NORM_PROC);
	collation = index->rd_indcollation[0];

	agg = palloc(aggSize);
	centerCounts = palloc(centerCountsSize);
	closestCenters = palloc(closestCentersSize);
	lowerBound = palloc_extended(lowerBoundSize, MCXT_ALLOC_HUGE);
	upperBound = palloc(upperBoundSize);
	s = palloc(sSize);
	halfcdist = palloc_extended(halfcdistSize, MCXT_ALLOC_HUGE);
	newcdist = palloc(newcdistSize);

	newCenters = IvfrqresVectorArrayInit(numCenters, centers->itemsize);
	newCenters->length = numCenters;

	InitCenters(index, samples, centers, lowerBound);

	for (int j = 0; j < numSamples; j++)
	{
		float		minDistance = FLT_MAX;
		int			closestCenter = 0;

		for (int k = 0; k < numCenters; k++)
		{
			float		distance = lowerBound[(Size) j * numCenters + k];

			if (distance < minDistance)
			{
				minDistance = distance;
				closestCenter = k;
			}
		}

		upperBound[j] = minDistance;
		closestCenters[j] = closestCenter;
	}

	for (int iteration = 0; iteration < 500; iteration++)
	{
		int			changes = 0;
		bool		rjreset;

		CHECK_FOR_INTERRUPTS();

		for (int j = 0; j < numCenters; j++)
		{
			Datum		vec = PointerGetDatum(IvfrqresVectorArrayGet(centers, j));

			for (int k = j + 1; k < numCenters; k++)
			{
				float		distance = 0.5 * DatumGetFloat8(FunctionCall2Coll(procinfo, collation, vec, PointerGetDatum(IvfrqresVectorArrayGet(centers, k))));

				halfcdist[(Size) j * numCenters + k] = distance;
				halfcdist[(Size) k * numCenters + j] = distance;
			}
		}

		for (int j = 0; j < numCenters; j++)
		{
			float		minDistance = FLT_MAX;

			for (int k = 0; k < numCenters; k++)
			{
				float		distance;

				if (j == k)
					continue;

				distance = halfcdist[(Size) j * numCenters + k];
				if (distance < minDistance)
					minDistance = distance;
			}

			s[j] = minDistance;
		}

		rjreset = iteration != 0;

		for (int j = 0; j < numSamples; j++)
		{
			bool		rj;

			if (upperBound[j] <= s[closestCenters[j]])
				continue;

			rj = rjreset;

			for (int k = 0; k < numCenters; k++)
			{
				Datum		vec;
				float		dxcx;

				if (k == closestCenters[j])
					continue;

				if (upperBound[j] <= lowerBound[(Size) j * numCenters + k])
					continue;

				if (upperBound[j] <= halfcdist[(Size) closestCenters[j] * numCenters + k])
					continue;

				vec = PointerGetDatum(IvfrqresVectorArrayGet(samples, j));

				if (rj)
				{
					dxcx = DatumGetFloat8(FunctionCall2Coll(procinfo, collation, vec, PointerGetDatum(IvfrqresVectorArrayGet(centers, closestCenters[j]))));

					lowerBound[(Size) j * numCenters + closestCenters[j]] = dxcx;
					upperBound[j] = dxcx;

					rj = false;
				}
				else
					dxcx = upperBound[j];

				if (dxcx > lowerBound[(Size) j * numCenters + k] || dxcx > halfcdist[(Size) closestCenters[j] * numCenters + k])
				{
					float		dxc = DatumGetFloat8(FunctionCall2Coll(procinfo, collation, vec, PointerGetDatum(IvfrqresVectorArrayGet(centers, k))));

					lowerBound[(Size) j * numCenters + k] = dxc;

					if (dxc < dxcx)
					{
						closestCenters[j] = k;
						upperBound[j] = dxc;
						changes++;
					}
				}
			}
		}

		ComputeNewCenters(samples, dimensions, agg, newCenters, centers, centerCounts, closestCenters, normprocinfo, collation, typeInfo);

		for (int j = 0; j < numCenters; j++)
			newcdist[j] = DatumGetFloat8(FunctionCall2Coll(procinfo, collation, PointerGetDatum(IvfrqresVectorArrayGet(centers, j)), PointerGetDatum(IvfrqresVectorArrayGet(newCenters, j))));

		for (int j = 0; j < numSamples; j++)
		{
			for (int k = 0; k < numCenters; k++)
			{
				float		distance = lowerBound[(Size) j * numCenters + k] - newcdist[k];

				if (distance < 0)
					distance = 0;

				lowerBound[(Size) j * numCenters + k] = distance;
			}
		}

		for (int j = 0; j < numSamples; j++)
			upperBound[j] += newcdist[closestCenters[j]];

		for (int j = 0; j < numCenters; j++)
			IvfrqresVectorArraySet(centers, j, IvfrqresVectorArrayGet(newCenters, j));

		if (changes == 0 && iteration != 0)
			break;
	}
}

static void
CheckElements(IvfrqresVectorArray centers, int dimensions, const IvfrqresTypeInfo *typeInfo)
{
	float	   *scratch = palloc_array_checked(float, dimensions);

	for (int i = 0; i < centers->length; i++)
	{
		for (int j = 0; j < dimensions; j++)
			scratch[j] = 0;

		typeInfo->sumCenter(IvfrqresVectorArrayGet(centers, i), dimensions, scratch);

		for (int j = 0; j < dimensions; j++)
		{
			if (isnan(scratch[j]))
				elog(ERROR, "NaN detected. Please report a bug.");

			if (isinf(scratch[j]))
				elog(ERROR, "Infinite value detected. Please report a bug.");
		}
	}
}

static void
CheckNorms(IvfrqresVectorArray centers, Relation index)
{
	FmgrInfo   *normprocinfo = IvfrqresOptionalProcInfo(index, IVFRQRES_NORM_PROC);
	Oid			collation = index->rd_indcollation[0];

	if (normprocinfo == NULL)
		return;

	for (int i = 0; i < centers->length; i++)
	{
		if (!IvfrqresCheckNorm(normprocinfo, collation, PointerGetDatum(IvfrqresVectorArrayGet(centers, i))))
			elog(ERROR, "Zero norm detected. Please report a bug.");
	}
}

static void
CheckCenters(Relation index, IvfrqresVectorArray centers, int dimensions, const IvfrqresTypeInfo *typeInfo)
{
	if (centers->length != centers->capacity)
		elog(ERROR, "Not enough centers. Please report a bug.");

	CheckElements(centers, dimensions, typeInfo);
	CheckNorms(centers, index);
}

void
IvfrqresKmeans(Relation index, IvfrqresVectorArray samples, IvfrqresVectorArray centers, int dimensions, const IvfrqresTypeInfo *typeInfo, Size memoryUsed)
{
	MemoryContext kmeansCtx = AllocSetContextCreate(CurrentMemoryContext,
													"Ivfrqres kmeans temporary context",
													ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldCtx = MemoryContextSwitchTo(kmeansCtx);

	if (samples->length == 0)
		RandomCenters(index, centers, dimensions, typeInfo);
	else
		ElkanKmeans(index, samples, centers, dimensions, typeInfo, memoryUsed);

	CheckCenters(index, centers, dimensions, typeInfo);

	MemoryContextSwitchTo(oldCtx);
	MemoryContextDelete(kmeansCtx);
}
