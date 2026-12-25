// meta-name: Movement Group 3D
// meta-description: Move independent CharacterBody3D nodes together, with optional worker preparation.

using _BINDINGS_NAMESPACE_;
using System;
using System.Collections.Generic;

// Register each body once. Compute its velocity in beforeMove and read contacts
// in afterMove. Do not also call MoveAndSlide on that body. Set this node's
// physics priority after input producers and before any consumers of contacts.
// Keep this node and its members on the main thread, in the same physics world.
public partial class _CLASS_ : _BASE_
{
    private sealed class Member
    {
        public CharacterBody3D Body;
        public Func<double, bool> Before;
        public Action<double> After;
        public bool Removed;

        public bool Active => !Removed && IsInstanceValid(Body) && Body.IsInsideTree()
            && !Body.IsQueuedForDeletion() && Body.CanProcess();
    }

    private readonly List<Member> _members = new();
    private readonly List<Member> _moving = new();
    private readonly _BINDINGS_NAMESPACE_.Collections.Array<CharacterBody3D> _bodies = new();
    private Action<double> _prepare;
    private Action _finish;
    private Action _discard;
    private bool _processing;

    // Return false from beforeMove to skip movement and afterMove for this tick.
    public void Register(CharacterBody3D body, Func<double, bool> beforeMove, Action<double> afterMove)
    {
        ArgumentNullException.ThrowIfNull(beforeMove);
        ArgumentNullException.ThrowIfNull(afterMove);
        if (!IsInstanceValid(body) || body.IsQueuedForDeletion())
            throw new ArgumentException("Invalid character.", nameof(body));

        foreach (var member in _members)
            if (!member.Removed && member.Body == body)
                throw new ArgumentException("Character already registered.", nameof(body));

        _members.Add(new Member { Body = body, Before = beforeMove, After = afterMove });
    }

    public void Unregister(CharacterBody3D body)
    {
        foreach (var member in _members)
            if (member.Body == body)
                member.Removed = true;
    }

    public override void _EnterTree()
    {
        GetTree().FramePrepare += PrepareFrame;
    }

    public override void _ExitTree()
    {
        GetTree().FramePrepare -= PrepareFrame;
        _discard?.Invoke();
    }

    private void PrepareFrame(double delta, long steps, double physicsDelta)
    {
        _discard?.Invoke();
        _members.RemoveAll(static member => member.Removed || !IsInstanceValid(member.Body));
        if (steps > 0 && CanProcess() && IsPhysicsProcessing() && !IsQueuedForDeletion())
            _prepare?.Invoke(physicsDelta);
    }

    public override void _PhysicsProcess(double delta)
    {
        if (_processing || IsQueuedForDeletion())
            return;

        _processing = true;
        try
        {
            _finish?.Invoke();
            // New members start on the next tick. Callbacks can retire members.
            int count = _members.Count;
            for (int i = 0; i < count; i++)
            {
                var member = _members[i];
                if (member.Active && member.Before(delta))
                    _moving.Add(member);
                if (!IsInsideTree() || IsQueuedForDeletion())
                    return;
            }

            _moving.RemoveAll(static member => !member.Active);
            foreach (var member in _moving)
                _bodies.Add(member.Body);

            if (_bodies.Count != 0)
                CharacterBody3D.MoveAndSlideBatch(_bodies);

            foreach (var member in _moving)
                if (member.Active)
                    member.After(delta);
        }
        finally
        {
            _discard?.Invoke();
            _bodies.Clear();
            _moving.Clear();
            _processing = false;
        }
    }

    // Optional. Use only when substantial independent work can overlap the tick.
    // Capture is read-only on the main thread. Solve must be a pure function of
    // values, with no references to nodes, resources, or physics server state.
    public Plan<TInput, TResult> EnablePreparation<TInput, TResult>(
        Func<CharacterBody3D, double, TInput> capture, Func<TInput, TResult> solve)
        where TInput : unmanaged, IEquatable<TInput>
        where TResult : unmanaged
    {
        ArgumentNullException.ThrowIfNull(capture);
        ArgumentNullException.ThrowIfNull(solve);
        if (_prepare != null)
            throw new InvalidOperationException("A planner is already attached.");

        var plan = new Plan<TInput, TResult>(solve);
        _prepare = dt =>
        {
            foreach (var member in _members)
                if (member.Active)
                    plan.Add(member.Body, capture(member.Body, dt));
            plan.Start();
        };
        _finish = plan.Join;
        _discard = plan.Discard;
        return plan;
    }

    public sealed class Plan<TInput, TResult>
        where TInput : unmanaged, IEquatable<TInput>
        where TResult : unmanaged
    {
        // The worker has no reference to the group or its membership dictionary.
        private sealed class Packet
        {
            public readonly List<TInput> Inputs = new();
            public TResult[] Results = System.Array.Empty<TResult>();
            public Func<TInput, TResult> Solve;
            public Exception Failure;

            public void Run()
            {
                try
                {
                    for (int i = 0; i < Inputs.Count; i++)
                        Results[i] = Solve(Inputs[i]);
                }
                catch (Exception ex)
                {
                    Failure = ex;
                }
            }
        }

        private readonly Packet _packet = new();
        private readonly Dictionary<CharacterBody3D, int> _slots = new();
        private readonly Callable _run;
        private long _task = -1;
        private ulong _tick;

        internal Plan(Func<TInput, TResult> solve)
        {
            _packet.Solve = solve;
            _run = Callable.From(_packet.Run);
        }

        internal void Add(CharacterBody3D body, TInput input)
        {
            _slots.Add(body, _packet.Inputs.Count);
            _packet.Inputs.Add(input);
        }

        internal void Start()
        {
            int count = _packet.Inputs.Count;
            if (count == 0)
                return;
            if (_packet.Results.Length < count)
                System.Array.Resize(ref _packet.Results, count);

            _packet.Failure = null;
            _task = WorkerThreadPool.AddTask(_run, true, "Character movement inputs");
            _tick = _task >= 0 ? Engine.GetPhysicsFrames() + 1 : 0;
        }

        internal void Join()
        {
            if (_task < 0)
                return;
            var status = WorkerThreadPool.WaitForTaskCompletion(_task);
            _task = -1;
            if (status != Error.Ok || _packet.Failure != null)
            {
                _tick = 0;
                GD.PushError($"Movement preparation failed ({status}). {_packet.Failure}");
            }
        }

        internal void Discard()
        {
            Join();
            _tick = 0;
            _packet.Inputs.Clear();
            _slots.Clear();
        }

        // Call from beforeMove with current, authoritative input. Changed goals,
        // catch-up ticks and skipped updates use the same calculation locally.
        public TResult Resolve(CharacterBody3D body, TInput current)
        {
            if (_task < 0 && _tick != 0 && _tick == Engine.GetPhysicsFrames() &&
                _slots.TryGetValue(body, out int i) && _packet.Inputs[i].Equals(current))
                return _packet.Results[i];

            return _packet.Solve(current);
        }
    }
}
