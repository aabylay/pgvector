#include "postgres.h"

#include <float.h>
#include <limits.h>
#include <math.h>

#include "access/genam.h"
#include "fmgr.h"
#include "ivfincres2.h"
#include "miscadmin.h"
#include "utils/memutils.h"
#include "utils/relcache.h"

#if PG_VERSION_NUM >= 160000
#include "varatt.h"
#endif

static void
InitCenters(Relation index, Ivfincres2VectorArray samples, Ivfincres2VectorArray centers, float *lowerBound)
{
	FmgrInfo   *procinfo;
	Oid			collation;
	float	   *weight = palloc_array_checked(float, samples->length);
	int			numCenters = centers->capacity;
	int			numSamples = samples->length;

	procinfo = index_getprocinfo(index, 1, IVFINCRES2_KMEANS_DISTANCE_PROC);
	collation = index->rd_indcollation[0];

	Ivfincres2VectorArrayAdd(centers, Ivfincres2VectorArrayGet(samples, pg_prng_uint32(&pg_global_prng_state) % samples->length));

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
			Datum		vec = PointerGetDatum(Ivfincres2VectorArrayGet(samples, j));
			double		distance;

			distance = DatumGetFloat8(FunctionCall2Coll(procinfo, collation, vec, PointerGetDatum(Ivfincres2VectorArrayGet(centers, i))));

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

		Ivfincres2VectorArrayAdd(centers, Ivfincres2VectorArrayGet(samples, j));
	}

	pfree(weight);
}

static void
NormCenters(const Ivfincres2TypeInfo *typeInfo, Oid collation, Ivfincres2VectorArray centers, int dimensions)
{
	MemoryContext normCtx = AllocSetContextCreate(CurrentMemoryContext,
												  "Ivfincres2 norm temporary context",
												  ALLOCSET_DEFAULT_SIZES);

	Ivfincres2NormVectors(typeInfo, collation, centers, dimensions, normCtx);
	MemoryContextDelete(normCtx);
}

static void
RandomCenters(Relation index, Ivfincres2VectorArray centers, int dimensions, const Ivfincres2TypeInfo *typeInfo)
{
	FmgrInfo   *normprocinfo = Ivfincres2OptionalProcInfo(index, IVFINCRES2_KMEANS_NORM_PROC);
	Oid			collation = index->rd_indcollation[0];
	float	   *x = palloc_array_checked(float, dimensions);

	while (centers->length < centers->capacity)
	{
		Pointer		center = Ivfincres2VectorArrayGet(centers, centers->length++);

		for (int i = 0; i < dimensions; i++)
			x[i] = (float) pg_prng_double(&pg_global_prng_state);

		typeInfo->updateCenter(center, dimensions, x);
	}

	if (normprocinfo != NULL)
		NormCenters(typeInfo, collation, centers, dimensions);
}

static void
ComputeNewCenters(Ivfincres2VectorArray samples, int dimensions, float *agg, Ivfincres2VectorArray newCenters, Ivfincres2VectorArray prevCenters, int *centerCounts, int *closestCenters, FmgrInfo *normprocinfo, Oid collation, const Ivfincres2TypeInfo *typeInfo)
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

		typeInfo->sumCenter(Ivfincres2VectorArrayGet(samples, i), dimensions, x);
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

		typeInfo->updateCenter(Ivfincres2VectorArrayGet(newCenters, i), dimensions, x);
	}

	if (normprocinfo != NULL)
	{
		NormCenters(typeInfo, collation, newCenters, dimensions);

		for (int i = 0; i < numCenters; i++)
		{
			if (!Ivfincres2CheckNorm(normprocinfo, collation, PointerGetDatum(Ivfincres2VectorArrayGet(newCenters, i))))
				Ivfincres2VectorArraySet(newCenters, i, Ivfincres2VectorArrayGet(prevCenters, i));
		}
	}
}

static void
ElkanKmeans(Relation index, Ivfincres2VectorArray samples, Ivfincres2VectorArray centers, int dimensions, const Ivfincres2TypeInfo *typeInfo, Size memoryUsed)
{
	FmgrInfo   *procinfo;
	FmgrInfo   *normprocinfo;
	Oid			collation;
	int			numCenters = centers->capacity;
	int			numSamples = samples->length;
	Ivfincres2VectorArray newCenters;
	float	   *agg;
	int		   *centerCounts;
	int		   *closestCenters;
	float	   *lowerBound;
	float	   *upperBound;
	float	   *s;
	float	   *halfcdist;
	float	   *newcdist;

	Size		newCentersSize = IVFINCRES2_VECTOR_ARRAY_SIZE(numCenters, centers->itemsize);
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

	Ivfincres2CheckMemoryUsage(totalSize);

	if (numCenters > INT_MAX / numCenters)
		elog(ERROR, "Indexing overflow detected. Please report a bug.");

	procinfo = index_getprocinfo(index, 1, IVFINCRES2_KMEANS_DISTANCE_PROC);
	normprocinfo = Ivfincres2OptionalProcInfo(index, IVFINCRES2_KMEANS_NORM_PROC);
	collation = index->rd_indcollation[0];

	agg = palloc(aggSize);
	centerCounts = palloc(centerCountsSize);
	closestCenters = palloc(closestCentersSize);
	lowerBound = palloc_extended(lowerBoundSize, MCXT_ALLOC_HUGE);
	upperBound = palloc(upperBoundSize);
	s = palloc(sSize);
	halfcdist = palloc_extended(halfcdistSize, MCXT_ALLOC_HUGE);
	newcdist = palloc(newcdistSize);

	newCenters = Ivfincres2VectorArrayInit(numCenters, centers->itemsize);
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
			Datum		vec = PointerGetDatum(Ivfincres2VectorArrayGet(centers, j));

			for (int k = j + 1; k < numCenters; k++)
			{
				float		distance = 0.5 * DatumGetFloat8(FunctionCall2Coll(procinfo, collation, vec, PointerGetDatum(Ivfincres2VectorArrayGet(centers, k))));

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
				float		minDistance;

				if (k == closestCenters[j])
					continue;

				if (upperBound[j] <= lowerBound[(Size) j * numCenters + k])
					continue;

				if (upperBound[j] <= halfcdist[(Size) closestCenters[j] * numCenters + k])
					continue;

				vec = PointerGetDatum(Ivfincres2VectorArrayGet(samples, j));

				if (rj)
				{
					upperBound[j] = DatumGetFloat8(FunctionCall2Coll(procinfo, collation, vec, PointerGetDatum(Ivfincres2VectorArrayGet(centers, closestCenters[j]))));

					lowerBound[(Size) j * numCenters + closestCenters[j]] = upperBound[j];

					rj = false;

					if (upperBound[j] <= lowerBound[(Size) j * numCenters + k])
						continue;

					if (upperBound[j] <= halfcdist[(Size) closestCenters[j] * numCenters + k])
						continue;
				}

				minDistance = DatumGetFloat8(FunctionCall2Coll(procinfo, collation, vec, PointerGetDatum(Ivfincres2VectorArrayGet(centers, k))));
				lowerBound[(Size) j * numCenters + k] = minDistance;

				if (minDistance < upperBound[j])
				{
					closestCenters[j] = k;
					upperBound[j] = minDistance;
					changes++;
				}
			}
		}

		ComputeNewCenters(samples, dimensions, agg, newCenters, centers, centerCounts, closestCenters, normprocinfo, collation, typeInfo);

		for (int j = 0; j < numCenters; j++)
			newcdist[j] = DatumGetFloat8(FunctionCall2Coll(procinfo, collation, PointerGetDatum(Ivfincres2VectorArrayGet(centers, j)), PointerGetDatum(Ivfincres2VectorArrayGet(newCenters, j))));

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
			Ivfincres2VectorArraySet(centers, j, Ivfincres2VectorArrayGet(newCenters, j));

		if (changes == 0 && iteration != 0)
			break;
	}
}

static void
CheckElements(Ivfincres2VectorArray centers, int dimensions, const Ivfincres2TypeInfo *typeInfo)
{
	float	   *scratch = palloc_array_checked(float, dimensions);

	for (int i = 0; i < centers->length; i++)
	{
		for (int j = 0; j < dimensions; j++)
			scratch[j] = 0;

		typeInfo->sumCenter(Ivfincres2VectorArrayGet(centers, i), dimensions, scratch);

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
CheckNorms(Ivfincres2VectorArray centers, Relation index)
{
	FmgrInfo   *normprocinfo = Ivfincres2OptionalProcInfo(index, IVFINCRES2_NORM_PROC);
	Oid			collation = index->rd_indcollation[0];

	if (normprocinfo == NULL)
		return;

	for (int i = 0; i < centers->length; i++)
	{
		if (!Ivfincres2CheckNorm(normprocinfo, collation, PointerGetDatum(Ivfincres2VectorArrayGet(centers, i))))
			elog(ERROR, "Zero norm detected. Please report a bug.");
	}
}

static void
CheckCenters(Relation index, Ivfincres2VectorArray centers, int dimensions, const Ivfincres2TypeInfo *typeInfo)
{
	if (centers->length != centers->capacity)
		elog(ERROR, "Not enough centers. Please report a bug.");

	CheckElements(centers, dimensions, typeInfo);
	CheckNorms(centers, index);
}

void
Ivfincres2Kmeans(Relation index, Ivfincres2VectorArray samples, Ivfincres2VectorArray centers, int dimensions, const Ivfincres2TypeInfo *typeInfo, Size memoryUsed)
{
	MemoryContext kmeansCtx = AllocSetContextCreate(CurrentMemoryContext,
													 "Ivfincres2 kmeans temporary context",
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
