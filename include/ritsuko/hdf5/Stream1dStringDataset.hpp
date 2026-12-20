#ifndef RITSUKO_HDF5_STREAM_1D_STRING_DATASET_HPP
#define RITSUKO_HDF5_STREAM_1D_STRING_DATASET_HPP

#include <vector>
#include <string>
#include <stdexcept>
#include <cassert>
#include <type_traits>
#include <algorithm>

#include "H5Cpp.h"
#include "sanisizer/sanisizer.hpp"

#include "ReclaimVlsMemory.hpp"
#include "../utils.hpp"
#include "../strnlen.hpp"
#include "../itoa.hpp"

/**
 * @file Stream1dStringDataset.hpp
 * @brief Stream a numeric 1-dimensional HDF5 dataset into memory.
 */

namespace ritsuko {

namespace hdf5 {

/**
 * @brief Options for `Stream1dStringDataset`.
 */
struct Stream1dStringDatasetOptions {
    /**
     * Size of the streaming chunks (in terms of the number of elements) to use for contiguous HDF5 datasets.
     * This is ignored for chunked datasets where the streaming chunk size is identical to the dataset chunk size. 
     */
    hsize_t contiguous_chunk_size = sanisizer::cap<hsize_t>(10000);
};

/**
 * @brief Stream a 1-dimensional HDF5 string dataset into memory.
 * @tparam DataSetPointer_ Class of a pointer to a `H5::DataSet`.
 * This can be raw or smart depending on the caller's management of its lifetime.
 *
 * This streams in a 1-dimensional HDF5 string dataset in a chunk-wise manner.
 * The aim is to enable inspection of the dataset contents while minimizing memory usage.
 */
template<class DataSetPointer_ = const H5::DataSet*>
class Stream1dStringDataset {
public:
    /**
     * @param data_ptr Pointer to a HDF5 dataset. 
     * It is assumed that this dataset is 1-dimensional.
     * It is also assumed that its datatype is an integer or float. 
     * If `data_ptr` is a raw pointer, it should not be deleted before the last call to any methods of this `Stream1dStringDataset` instance. 
     * @param length Length of the dataset, i.e., the extent of its sole dimension.
     * @param options Further options.
     */
    Stream1dStringDataset(DataSetPointer_ data_ptr, hsize_t length, const Stream1dStringDatasetOptions& options) :
        my_data_ptr(std::move(data_ptr)), 
        my_full_length(length), 
        my_block_size([&]{
            assert(my_data_ptr->getSpace().getSimpleExtentNdims() == 1);
            hsize_t output;
            const auto& plist = my_data_ptr->getCreatePlist();
            if (plist.getLayout() == H5D_CHUNKED) {
                plist.getChunk(1, &output);
            } else {
                output = std::min(length, options.contiguous_chunk_size);
            }
            return output;
        }()),
        my_mspace(1, &my_block_size),
        my_fspace(1, &my_full_length),
        my_dtype(my_data_ptr->getDataType()),
        my_is_variable(my_dtype.isVariableStr())
    {
        assert(my_dtype.getClass() == H5T_STRING);
        if (my_is_variable) {
            sanisizer::resize(my_var_buffer, my_block_size);
        } else {
            my_fixed_length = my_dtype.getSize();
            my_fix_buffer.resize(sanisizer::product<I<decltype(my_fix_buffer.size())> >(my_fixed_length, my_block_size));
        }
    }

public:
    /**
     * @return Size of each chunk, in terms of the number of elements.
     */
    hsize_t chunk_size() const {
        return my_block_size;
    }

    /**
     * Load the contents of the next chunk in the dataset, with custom handlers for fixed or variable string types.
     *
     * @tparam SetFixed_ Functor with a `void(hsize_t i, const char* start, const char* end)` signature.
     * `i` is the position in the current chunk, `start` is a pointer to a start of the string, and `end` is a pointer one-past-the-end of the string.
     * The sequence of characters in the interval defined by the two pointers is not null-terminated.
     * @tparam SetVariable_ Functor with a `void(hsize_t i, const char* ptr)` signature.
     * `i` is the position in the current chunk and `ptr` refers to a C-style (i.e., null-terminated) string.
     *
     * @param set_fixed Function to use for handling strings from fixed-length datasets.
     * For the first argument, this method will pass each consecutive integer in \f$[0, X)\f$ where \f$X\f$ is the return value of this method.
     * The second and third arguments may not remain valid after `set_fixed` returns, so the string contents should be copied if persistence is desired.
     * This function is not called if the dataset uses variable-length strings.
     * @param set_variable Function to use for handling strings from variable-length datasets.
     * For the first argument, this method will pass each consecutive integer in \f$[0, X)\f$ where \f$X\f$ is the return value of this method.
     * The second argument may not remain valid after `set_variable` returns, so the string contents should be copied if persistence is desired.
     * This function is not called if the dataset uses fixed-length strings.
     *
     * @return Number of elements loaded in the current chunk.
     * If zero is returned, the dataset traversal is complete.
     */
    template<typename SetFixed_, typename SetVariable_>
    hsize_t load(SetFixed_ set_fixed, SetVariable_ set_variable) {
        my_last_loaded += my_available;
        my_available = sanisizer::min(my_full_length - my_last_loaded, my_block_size);
        if (my_available == 0) {
            return 0;
        }

        constexpr hsize_t zero = 0;
        my_mspace.selectHyperslab(H5S_SELECT_SET, &my_available, &zero);
        my_fspace.selectHyperslab(H5S_SELECT_SET, &my_available, &my_last_loaded);

        if (my_is_variable) {
            my_data_ptr->read(my_var_buffer.data(), my_dtype, my_mspace, my_fspace);
            const auto& plist = H5::DSetMemXferPropList::DEFAULT;
            [[maybe_unused]] ReclaimVlsMemory deletor(&my_dtype, &my_mspace, &plist, my_var_buffer.data());
            for (hsize_t i = 0; i < my_available; ++i) {
                if (my_var_buffer[i] == NULL) {
                    throw std::runtime_error("detected a NULL pointer for a variable length string at position " + itoa(start() + i));
                }
                set_variable(i, my_var_buffer[i]);
            }

        } else {
            my_data_ptr->read(my_fix_buffer.data(), my_dtype, my_mspace, my_fspace);
            for (I<decltype(my_available)> i = 0; i < my_available; ++i) {
                auto bptr = my_fix_buffer.data() + sanisizer::product_unsafe<std::size_t>(i, my_fixed_length);
                set_fixed(i, bptr, bptr + strnlen(bptr, my_fixed_length));
            }
        }

        return my_available;
    }

    /**
     * Load the contents of the next chunk in the dataset.
     *
     * @param[out] buffer Pointer to an array of `chunk_size()`, where each entry is a valid `std::string`.
     * On output, this contains the contents of the current chunk in its first \f$X\f$ elements,
     * where \f$X\f$ is the return value of this method.
     *
     * @return Number of elements loaded in the current chunk.
     * If zero is returned, the dataset traversal is complete.
     */
    hsize_t load(std::string* buffer) {
        return load(
            [&](hsize_t i, const char* start, const char* end) -> void {
                auto& curstr = buffer[i];
                curstr.clear();
                curstr.insert(curstr.end(), start, end);
            },
            [&](hsize_t i, const char* c_str) -> void {
                auto& curstr = buffer[i];
                curstr.clear();
                curstr.insert(0, c_str);
            }
        );
    }

    /**
     * Get the start position of the current chunk, i.e., the index of the first element in the chunk. 
     * That is, `buffer[j]` corresponds to the `start() + j`-th element of the dataset.
     * This should only be called after `load()`.
     *
     * @return Start position of the current chunk.
     */
    hsize_t start() const {
        return my_last_loaded;
    }

private:
    DataSetPointer_ my_data_ptr;
    hsize_t my_full_length, my_block_size;
    H5::DataSpace my_mspace;
    H5::DataSpace my_fspace;

    H5::DataType my_dtype;
    bool my_is_variable;
    std::vector<char*> my_var_buffer;
    std::size_t my_fixed_length = 0;
    std::vector<char> my_fix_buffer;

    hsize_t my_last_loaded = 0;
    hsize_t my_available = 0;

    static_assert(std::is_base_of<H5::DataSet, I<decltype(*my_data_ptr)> >::value);
};

}

}

#endif
