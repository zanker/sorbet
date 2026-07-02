# frozen_string_literal: true
# typed: strict

module T::Props
  module Private
    # Generates a specialized `__t_props_generated_initialize` implementation for
    # a subclass of T::Props::WeakConstructor (and, via the `constructor`
    # semantics, T::Props::Constructor).
    #
    # This replaces the generic per-instance dispatch through
    # `construct_props_with_defaults` / `construct_props_without_defaults` (each
    # of which iterates a Hash and calls a bound setter proc per prop) with a
    # single straight-line method compiled once per class. Setter validation and
    # error reporting still go through the exact same bound setter procs (looked
    # up from a frozen per-class data array), so semantics -- including error
    # classes, messages, the set-even-when-the-handler-does-not-raise behavior,
    # and the `val || hash.key?` count -- are byte-identical to the interpreted
    # path. The wins come from removing the two decorator dispatches, the two
    # `Hash#each_pair` loops, and (for the common default shapes) the
    # `ApplyDefault` virtual dispatch.
    module InitializerGenerator
      extend T::Sig

      # Semantics for props without defaults: Constructor raises on a missing
      # required prop, WeakConstructor silently ignores absent props.
      CONSTRUCTOR = :constructor
      WEAK_CONSTRUCTOR = :weak_constructor

      # Builds the source for `__t_props_generated_initialize(hash)` and, as a
      # side effect, installs the frozen runtime-object array the source reads
      # from via a `__t_props_init_data` singleton method on `cls`.
      #
      # Returns a delegating body (calling the two decorator methods exactly as
      # the interpreted path does) when the decorator methods have been
      # overridden away from the stock modules, or when any prop name is not a
      # plain identifier (hyphens are valid in prop names but not in ivar/def
      # syntax).
      T::Sig::WithoutRuntime.sig do
        params(
          cls: T::Module[T.anything],
          props_with_defaults: T::Hash[Symbol, T::Props::Private::ApplyDefault],
          props_without_defaults: T::Hash[Symbol, T::Props::Private::SetterFactory::BoundSetterProc],
          without_defaults_semantics: Symbol,
          stock_decorator_methods: T::Boolean,
        )
          .returns(String)
          .checked(:never)
      end
      def self.generate(cls, props_with_defaults, props_without_defaults, without_defaults_semantics, stock_decorator_methods)
        safe_names = props_with_defaults.each_key.all? { |p| safe_name?(p) } &&
                     props_without_defaults.each_key.all? { |p| safe_name?(p) }

        if !stock_decorator_methods || !safe_names
          return delegating_source
        end

        data = []
        parts = []

        props_with_defaults.each_pair do |prop, apply_default|
          idx = data.size
          data << apply_default
          parts << with_default_part(prop, apply_default, idx)
        end

        props_without_defaults.each_pair do |prop, bound_setter|
          idx = data.size
          data << bound_setter
          parts << if without_defaults_semantics == CONSTRUCTOR
            constructor_without_default_part(prop, idx)
          else
            weak_without_default_part(prop, idx)
          end
        end

        frozen_data = data.freeze
        T::Configuration.without_ruby_warnings do
          cls.define_singleton_method(:__t_props_init_data) { frozen_data }
        end

        <<~RUBY
          def __t_props_generated_initialize(hash)
            found = 0
            data = self.class.__t_props_init_data
            #{parts.join("\n\n")}
            found
          end
        RUBY
      end

      T::Sig::WithoutRuntime.sig { params(prop: Symbol).returns(T::Boolean).checked(:never) }
      private_class_method def self.safe_name?(prop)
        !!T::Props::Decorator::SAFE_LITERAL_DEF_NAME.match?(prop.to_s)
      end

      T::Sig::WithoutRuntime.sig { returns(String).checked(:never) }
      private_class_method def self.delegating_source
        <<~RUBY
          def __t_props_generated_initialize(hash)
            decorator = self.class.decorator
            decorator.construct_props_with_defaults(self, hash) +
              decorator.construct_props_without_defaults(self, hash)
          end
        RUBY
      end

      T::Sig::WithoutRuntime.sig do
        params(prop: Symbol, apply_default: T::Props::Private::ApplyDefault, idx: Integer)
          .returns(String)
          .checked(:never)
      end
      private_class_method def self.with_default_part(prop, apply_default, idx)
        <<~RUBY
          if hash.key?(:#{prop})
            data[#{idx}].bound_setter_proc.call(self, hash[:#{prop}])
            found += 1
          else
            #{default_assignment(prop, apply_default, idx)}
          end
        RUBY
      end

      T::Sig::WithoutRuntime.sig do
        params(prop: Symbol, apply_default: T::Props::Private::ApplyDefault, idx: Integer)
          .returns(String)
          .checked(:never)
      end
      private_class_method def self.default_assignment(prop, apply_default, idx)
        case apply_default
        when T::Props::Private::ApplyPrimitiveDefault
          literal = apply_default.default
          case literal
          # Only immutable, interned values are inlined as literals so that the
          # assigned object is identical to what `set_default` would store. In
          # particular String is intentionally excluded: an `ApplyPrimitiveDefault`
          # String default is a shared frozen instance, but a source literal would
          # allocate a fresh (unfrozen) String on every construction.
          when Integer, Symbol, TrueClass, FalseClass, NilClass
            "@#{prop} = #{literal.inspect}"
          else
            "data[#{idx}].set_default(self)"
          end
        when T::Props::Private::ApplyEmptyArrayDefault
          "@#{prop} = []"
        when T::Props::Private::ApplyEmptyHashDefault
          "@#{prop} = {}"
        else
          "data[#{idx}].set_default(self)"
        end
      end

      T::Sig::WithoutRuntime.sig { params(prop: Symbol, idx: Integer).returns(String).checked(:never) }
      private_class_method def self.weak_without_default_part(prop, idx)
        <<~RUBY
          if hash.key?(:#{prop})
            data[#{idx}].call(self, hash[:#{prop}])
            found += 1
          end
        RUBY
      end

      T::Sig::WithoutRuntime.sig { params(prop: Symbol, idx: Integer).returns(String).checked(:never) }
      private_class_method def self.constructor_without_default_part(prop, idx)
        <<~RUBY
          begin
            val = hash[:#{prop}]
            data[#{idx}].call(self, val)
            if val || hash.key?(:#{prop})
              found += 1
            end
          rescue ::TypeError, ::T::Props::InvalidValueError
            if !hash.key?(:#{prop})
              raise ::ArgumentError.new("Missing required prop `#{prop}` for class `\#{self.class.name}`")
            else
              raise
            end
          end
        RUBY
      end
    end
  end
end
