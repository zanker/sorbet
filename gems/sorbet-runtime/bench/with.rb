# frozen_string_literal: true
# typed: true

require 'benchmark'

require_relative '../lib/sorbet-runtime'

module SorbetBenchmarks
  module With
    # Same shape as bench/constructor.rb's Example, so `with()` rows below are
    # directly comparable to that file's construction rows.
    class Example < T::Struct
      class Subdoc < T::Struct
        prop :prop, String
      end

      prop :prop1, T.nilable(Integer)
      prop :prop2, Integer, default: 0
      prop :prop3, Integer
      prop :prop4, T::Array[Integer]
      prop :prop5, T::Array[Integer], default: []
      prop :prop6, T::Hash[String, Integer]
      prop :prop7, T::Hash[String, Integer], default: {}
      prop :prop8, T.nilable(Subdoc)
      prop :prop9, T::Array[Subdoc], default: []
      prop :prop10, T::Hash[String, Subdoc], default: {}
    end

    def self.time_block(name, iterations_of_block: 1_000_000, iterations_in_block: 2, &blk)
      10_000.times(&blk) # warmup

      GC.start
      GC.disable
      before_alloc = GC.stat(:total_allocated_objects)

      t0 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
      iterations_of_block.times(&blk)
      duration_s = Process.clock_gettime(Process::CLOCK_MONOTONIC) - t0

      after_alloc = GC.stat(:total_allocated_objects)
      GC.enable

      ns_per_iter = duration_s * 1_000_000_000 / (iterations_of_block * iterations_in_block)
      allocs_per_iter = (after_alloc - before_alloc) / (iterations_of_block * iterations_in_block)
      duration_str = ns_per_iter >= 1000 ? "#{(ns_per_iter / 1000).round(3)} μs" : "#{ns_per_iter.round(3)} ns"
      puts "#{name}: #{duration_str}"
      puts "Allocations per iteration for #{name}: #{allocs_per_iter}"
    end

    def self.run
      subdoc = Example::Subdoc.new(prop: '').freeze

      mostly_nil = Example.new(
        prop3: 0,
        prop4: [],
        prop6: {},
      )

      all_set = Example.new(
        prop1: 0,
        prop2: 0,
        prop3: 0,
        prop4: [1, 2, 3].freeze,
        prop5: [1, 2, 3].freeze,
        prop6: {'foo' => 1, 'bar' => 2}.freeze,
        prop7: {'foo' => 1, 'bar' => 2}.freeze,
        prop8: subdoc,
        prop9: [subdoc, subdoc].freeze,
        prop10: {'foo' => subdoc, 'bar' => subdoc}.freeze,
      )

      time_block(
        "T::Struct#with, 1 of 10 props changed, mostly-nil instance",
        iterations_of_block: 200_000, iterations_in_block: 1
      ) do
        mostly_nil.with(prop1: 42)
      end

      time_block(
        "T::Struct#with, 1 of 10 props changed, all-set instance",
        iterations_of_block: 200_000, iterations_in_block: 1
      ) do
        all_set.with(prop1: 42)
      end

      time_block(
        "T::Struct#with, 3 of 10 props changed (incl. nested subdoc hash), all-set instance",
        iterations_of_block: 200_000, iterations_in_block: 1
      ) do
        all_set.with(prop1: 42, prop3: 7, prop8: {prop: 'x'})
      end
    end
  end
end
