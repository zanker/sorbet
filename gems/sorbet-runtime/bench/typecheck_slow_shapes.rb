# frozen_string_literal: true
# typed: true

require 'benchmark'

require_relative '../lib/sorbet-runtime'

module SorbetBenchmarks
  # Benchmarks for the two fully generic call-validation paths in
  # `T::Private::Methods::CallValidation`: `validate_call_skip_block_type`
  # (call_validation.rb:188-262) and `validate_call` (call_validation.rb:386-481).
  #
  # Every existing typecheck benchmark (bench/typecheck.rb, bench/typecheck_kwargs_splat.rb)
  # routes to one of the fast/medium/specialized wrappers built by
  # `CallValidation.create_validator_method`, so the two paths every one of those wrappers
  # exists to avoid had zero coverage. Each sig shape below is deliberately excluded from
  # every wrapper above it in `create_validator_method` -- see the comment on each method for
  # exactly which gate excludes it. Routing was verified independently with a `Module#prepend`
  # counter probe on both `validate_call*` entry points (see the commit message for the
  # observed per-shape counts).
  module TypecheckSlowShapes
    extend T::Sig

    # Gives `sig { bind(BindTarget) }` below a legitimate, non-degenerate target: an ordinary
    # instance method with an explicit runtime `bind` check layered on top of the type Ruby
    # dispatch already enforces via the receiver.
    class BindTarget
      extend T::Sig

      sig { bind(BindTarget).params(x: Integer).void }
      def bound_method(x); end
    end

    FIVE_POSITIONAL_ARGS = [1, 2, 3, 4, 5].freeze
    REST_ARGS = [1, 2, 3].freeze
    KEYREST_HASH = {a: 1, b: 2, c: 3}.freeze
    REST_AND_KEYREST_ARGS = [1, 2].freeze
    BIND_TARGET = BindTarget.new

    def self.time_block(name, iterations_of_block: 1_000_000, iterations_in_block: 2, &blk)
      10_000.times(&blk) # warmup; also settles each method onto its steady-state wrapper

      GC.start
      GC.disable
      before_alloc = GC.stat(:total_allocated_objects)

      t0 = Process.clock_gettime(Process::CLOCK_MONOTONIC)
      iterations_of_block.times(&blk)
      duration_s = Process.clock_gettime(Process::CLOCK_MONOTONIC) - t0

      after_alloc = GC.stat(:total_allocated_objects)
      GC.enable

      ns_per_iter = duration_s * 1_000_000_000 / (iterations_of_block * iterations_in_block)
      duration_str = ns_per_iter >= 1000 ? "#{(ns_per_iter / 1000).round(3)} μs" : "#{ns_per_iter.round(3)} ns"
      puts "#{name}: #{duration_str}"
      puts "Allocations for #{name}: #{after_alloc - before_alloc}"
    end

    def self.run
      time_block("sig {params(a: Integer, b: Integer, c: Integer, d: Integer, e: Integer).void} (5 positional args)") do
        five_positional(*FIVE_POSITIONAL_ARGS)
        five_positional(*FIVE_POSITIONAL_ARGS)
      end

      time_block("sig {params(rest: Integer).void} (bare *rest, no kwargs)") do
        bare_splat(*REST_ARGS)
        bare_splat(*REST_ARGS)
      end

      time_block("sig {params(opts: Integer).void} (typed **keyrest)") do
        typed_keyrest(**KEYREST_HASH)
        typed_keyrest(**KEYREST_HASH)
      end

      time_block("sig {params(rest: Integer, opts: Integer).void} (*rest plus **keyrest)") do
        splat_plus_keyrest(*REST_AND_KEYREST_ARGS, **KEYREST_HASH)
        splat_plus_keyrest(*REST_AND_KEYREST_ARGS, **KEYREST_HASH)
      end

      time_block("sig {bind(BindTarget).params(x: Integer).void}") do
        BIND_TARGET.bound_method(1)
        BIND_TARGET.bound_method(2)
      end

      time_block("sig {params(x: Integer, blk: T.proc.returns(Integer)).returns(Integer)} (kwargs + required block)") do
        kwargs_plus_required_block(x: 1) { 1 }
        kwargs_plus_required_block(x: 2) { 2 }
      end
    end

    # Excluded from every wrapper because `arg_types.length == 5` fails the shared `< 5` gate on
    # `ok_for_fast_path`, `ok_for_specialized_path`, and `kwargs_positional_path`
    # (call_validation.rb:103,109,137); no kwargs, so `kwargs_positional_path` is also excluded
    # via `!kwarg_types.empty?`. Falls through to `create_validator_slow_skip_block_type`.
    sig { params(a: Integer, b: Integer, c: Integer, d: Integer, e: Integer).void }
    def self.five_positional(a, b, c, d, e); end

    # A non-nil `rest_type` fails `has_fixed_arity`'s `rest.nil?` (excluding `ok_for_fast_path`)
    # and `ok_for_specialized_path`'s own `rest_type.nil?` check (call_validation.rb:100,108).
    # No kwargs, so `kwargs_positional_path` is excluded via `!kwarg_types.empty?`
    # (call_validation.rb:135). Falls through to `create_validator_slow_skip_block_type`.
    sig { params(rest: Integer).void }
    def self.bare_splat(*rest); end

    # A non-nil `keyrest_type` fails `has_fixed_arity` and `ok_for_specialized_path`'s
    # `keyrest_type.nil?` check (call_validation.rb:100,109), and also fails
    # `kwargs_positional_path`'s own `keyrest_type.nil?` check (call_validation.rb:135). Falls
    # through to `create_validator_slow_skip_block_type`.
    sig { params(opts: Integer).void }
    def self.typed_keyrest(**opts); end

    # Combines a rest arg with a typed keyrest, so it is excluded from every wrapper for both
    # reasons above at once. Falls through to `create_validator_slow_skip_block_type`.
    sig { params(rest: Integer, opts: Integer).void }
    def self.splat_plus_keyrest(*rest, **opts); end

    # A non-nil `method_sig.bind` is excluded by name from `ok_for_fast_path`,
    # `ok_for_specialized_path`, and `kwargs_positional_path` (`!method_sig.bind`,
    # call_validation.rb:103,108,134). Falls through to `create_validator_slow_skip_block_type`
    # (no block declared, so `can_skip_block_type` stays true); the wrapper's `method_sig.bind`
    # branch (call_validation.rb:192-204) then runs on every call.
    sig { bind(BindTarget).params(x: Integer).void }
    def self.bound_method(x); end

    # A required (non-nilable) block type makes `can_skip_block_type` false
    # (`Signature#wrapper_shape`, signature.rb:203), which excludes `kwargs_path`,
    # `optional_args_path`, and `kwargs_positional_path` outright, and excludes
    # `required_block_path` via `has_fixed_arity` being false (kwargs are present). With every
    # specialized wrapper excluded and `can_skip_block_type` false, this is the one shape here
    # that falls all the way through to `create_validator_slow`, i.e. the full `validate_call`
    # (not the `_skip_block_type` variant), including its block-type check.
    sig { params(x: Integer, blk: T.proc.returns(Integer)).returns(Integer) }
    def self.kwargs_plus_required_block(x:, &blk)
      yield
    end
  end
end
